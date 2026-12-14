#include "MainComponent.h"
#include "FfmpegDecode.h"
#include "MixGraph.h"
#include "MixStrips.h"
#include "PluginLoad.h"
#include "PluginFolders.h"
#include <set>
#include <map>

namespace
{
    // Small window that owns a plugin editor and cleans it up on close.
    class PluginEditorWindow : public juce::DocumentWindow
    {
    public:
        PluginEditorWindow (const juce::String& name, juce::AudioProcessorEditor* editor)
            : DocumentWindow (name, juce::Colours::black, DocumentWindow::closeButton)
        {
            setUsingNativeTitleBar (true);
            setContentOwned (editor, true);
            setResizable (editor->isResizable(), false);
            centreWithSize (juce::jmax (200, editor->getWidth()),
                            juce::jmax (100, editor->getHeight()));
            setVisible (true);
        }

        void closeButtonPressed() override { setVisible (false); }
    };
}

//==============================================================================
MainComponent::MainComponent()
{
    setLookAndFeel (&snLaf);      // つまみとフェーダーの共通デザイン(sn-lookandfeel)
    juce::addDefaultFormatsToManager (formatManager);
    audioFormats.registerBasicFormats();
    loadKnownPlugins();
    startSoundDiag();       // before the device opens: its first moves are logged too

    // --- audio + MIDI device ---
    std::unique_ptr<juce::XmlElement> savedAudio (juce::XmlDocument::parse (audioStateFile()));
    deviceManager.initialise (8, 2, savedAudio.get(), true);   // request up to 8 inputs / 2 outputs
    ensureOutputDevice();   // the saved device may be gone (unplugged): never start silent
    deviceManager.addChangeListener (this);

    // --- processor graph: build the fixed IO nodes + resident file player ---
    audioInNode  = graph.addNode (std::make_unique<Graph::AudioGraphIOProcessor> (Graph::AudioGraphIOProcessor::audioInputNode));
    audioOutNode = graph.addNode (std::make_unique<Graph::AudioGraphIOProcessor> (Graph::AudioGraphIOProcessor::audioOutputNode));
    midiInNode   = graph.addNode (std::make_unique<Graph::AudioGraphIOProcessor> (Graph::AudioGraphIOProcessor::midiInputNode));

    {
        auto tap = std::make_unique<OutputTap>();
        outputTap = tap.get();
        tapNode = graph.addNode (std::move (tap));
    }
    {
        auto fp = std::make_unique<FilePlayerProcessor>();
        filePlayer = fp.get();
        filePlayerNode = graph.addNode (std::move (fp));
    }
    for (int t = 0; t < numTracks; ++t)
    {
        auto st = std::make_unique<TrackStrip>();
        strips[t] = st.get();
        stripNode[t] = graph.addNode (std::move (st));
        auto mf = std::make_unique<MidiChannelFilter>();
        midiFilters[t] = mf.get();
        mf->setLiveFeed (true);      // live: the track's own input (routeMidi), not the merged MIDI input node
        midiFilterNode[t] = graph.addNode (std::move (mf));
    }
    {
        auto ms = std::make_unique<TrackStrip>();
        masterStrip = ms.get();
        masterStripNode = graph.addNode (std::move (ms));
    }
    for (int t = 0; t < numTracks; ++t)
        for (int n = 0; n < 2; ++n)
        {
            auto sl = std::make_unique<TrackStrip>();
            sl->setGainDb (-100.0f);                 // a send starts off
            sendLevel[t][n] = sl.get();
            sendNode[t][n] = graph.addNode (std::move (sl));
        }
    for (int n = 0; n < 2; ++n)
    {
        auto rs = std::make_unique<TrackStrip>();
        busReturn[n] = rs.get();
        busReturnNode[n] = graph.addNode (std::move (rs));
    }
    midiFilters[trkInst2]->setMask (0);   // INST 2 / 3 get no MIDI until channels are assigned (INST 1: every channel)
    midiFilters[trkInst3]->setMask (0);
    loadTracks();
    {
        MixerPanel::Hooks hooks;
        // a slot id from the panel's (index, insert): the insert of a track, the FX of a send bus, or (INST) the instrument itself
        auto slotOf = [] (int index, bool insert)
        {
            if (insert)                          return (int) slotInsertBase + index;
            if (index >= MixerPanel::firstBus)   return (int) slotBusBase + index - MixerPanel::firstBus;
            return -1;
        };
        hooks.load = [this, slotOf] (int i, bool insert)
        {
            if (const int slot = slotOf (i, insert); slot >= 0) loadPluginDialog (false, slot);
            else                                                 loadPluginDialog (true, i);
        };
        hooks.editor = [this, slotOf] (int i, bool insert)
        {
            if (const int slot = slotOf (i, insert); slot >= 0)   toggleEditorFor (fxSlot (slot).node, fxSlot (slot).name, fxSlot (slot).editor);
            else if (i == trkInst1)                               toggleEditorFor (instrumentNode, currentInstrumentName, instEditorWindow);
            else                                                  toggleEditorFor (extra (i).node, extra (i).name, extra (i).editor);
        };
        hooks.remove = [this, slotOf] (int i, bool insert)
        {
            if (const int slot = slotOf (i, insert); slot >= 0)   removeSlotEffect (slot);
            else if (i == trkInst1)                               removeInstrument();
            else                                                  removeExtraInstrument (i);
        };
        hooks.describe = [this] (int i, bool insert) { return describeTrack (i, insert); };
        hooks.soloChanged = [this] { updateSolo(); };
        hooks.sendChanged = [this] { markBakeDirty(); };
        hooks.getMidiInput = [this] (int i)
        {
            const juce::SpinLock::ScopedLockType sl (midiRouteLock);
            return i >= trkInst1 && i < numTracks ? trackMidiInId[i] : juce::String();
        };
        hooks.setMidiInput = [this] (int i, const juce::String& id) { setTrackMidiInput (i, id); };
        hooks.stripChanged = [this] (int i)
        {
            if (i < numTracks)                            markMixChanged (i);
            else if (i == MixerPanel::masterIndex)        markMixChanged (-1);
        };

        MixerPanel::Wiring wire;
        for (int t = 0; t < numTracks; ++t)
        {
            wire.strip[t] = strips[t];
            wire.filter[t] = midiFilters[t];
            for (int n = 0; n < 2; ++n)
                wire.send[t][n] = sendLevel[t][n];
        }
        wire.strip[MixerPanel::firstBus] = busReturn[0];
        wire.strip[MixerPanel::firstBus + 1] = busReturn[1];
        wire.strip[MixerPanel::masterIndex] = masterStrip;
        mixerPanel = std::make_unique<MixerPanel> (wire, std::move (hooks));
        addAndMakeVisible (*mixerPanel);
    }

    player.setProcessor (&graph);
    graph.setPlayHead (&liveTransport);
    deviceManager.addAudioCallback (&player);
    deviceManager.addMidiInputDeviceCallback ({}, this);      // every hardware message: tracks (routeMidi), thru, take recorder
    rebuildConnections();

    // === UI ===
    auto addBtn = [this] (juce::Button& b) { addAndMakeVisible (b); };
    addBtn (audioSettingsButton); addBtn (resetAudioButton);
    addBtn (noSoundButton);       addBtn (diagLogButton);       addBtn (midiMonitorButton);
    midiMonitorButton.onClick = [this] { showMidiMonitor(); };
    addAndMakeVisible (diagLabel);
    diagLabel.setFont (juce::FontOptions (11.0f));
    diagLabel.setColour (juce::Label::textColourId, juce::Colours::grey);
    noSoundButton.setTooltip ("Heard nothing? Click: the diag log gets a MARK with what the audio path did in the last 3 seconds");
    noSoundButton.onClick = [this]
    {
        soundDiag.mark ("user: no sound");
        setStatus ("Marked in the diag log: " + soundDiag.getLogFile().getFileName());
    };
    diagLogButton.onClick = [this] { soundDiag.getLogFile().revealToUser(); };
    addBtn (loadButton); addBtn (editorButton);
    addBtn (clearButton);         addBtn (bypassButton); addBtn (midiThruButton);
    addBtn (loadInstButton);      addBtn (instEditorButton); addBtn (clearInstButton);
    addBtn (openMidiButton);      addBtn (mpeButton);
    addBtn (openFileButton);      addBtn (playButton); addBtn (stopButton); addBtn (loopButton);

    audioSettingsButton.onClick = [this] { showAudioSettings(); };
    resetAudioButton.onClick    = [this]
    {
        // One-click recovery when the ASIO driver goes irregular (post-xrun).
        const bool wasPlaying = filePlayer->transport.isPlaying();
        filePlayer->transport.stop();
        soundDiag.event ("user: Reset ASIO");
        deviceManager.closeAudioDevice();
        deviceManager.restartLastAudioDevice();
        rebuildConnections();
        if (wasPlaying) filePlayer->transport.start();
        setStatus ("Audio device restarted.");
    };
    loadButton.onClick          = [this] { loadPluginDialog (false); };
    loadInstButton.onClick      = [this] { loadPluginDialog (true); };
    editorButton.onClick        = [this] { toggleEditorFor (effectNode, currentEffectName, editorWindow); };
    instEditorButton.onClick    = [this] { toggleEditorFor (instrumentNode, currentInstrumentName, instEditorWindow); };
    clearButton.onClick         = [this] { removeEffect(); };
    clearInstButton.onClick     = [this] { removeInstrument(); };

    // MIDI thru to a hardware synth: off unless it was left on (no device assumed)
    midiThru = midiThruFile().existsAsFile() && midiThruFile().loadFileAsString().trim() == "1";
    midiThruButton.setToggleState (midiThru.load(), juce::dontSendNotification);
    midiThruButton.onClick = [this]
    {
        midiThru = midiThruButton.getToggleState();
        midiThruFile().replaceWithText (midiThru.load() ? "1" : "0");
    };
    bypassButton.onClick   = [this]
    {
        // In pre-render mode the live FX node stays bypassed (render thread owns the sound).
        if (effectNode != nullptr && ! preRenderActive())
            effectNode->setBypassed (bypassButton.getToggleState());
    };

    // --- source selector ---
    sourceLabel.setJustificationType (juce::Justification::centredRight);
    addAndMakeVisible (sourceLabel);
    addAndMakeVisible (sourceCombo);
    sourceCombo.addItem ("Live input (audio in)", srcLive);
    sourceCombo.addItem ("VST instrument (MIDI)", srcInstrument);
    sourceCombo.addItem ("Audio file player",     srcFile);
    sourceCombo.setSelectedId (srcLive, juce::dontSendNotification);
    sourceCombo.onChange = [this]
    {
        if (currentSourceMode() != srcFile && preRenderButton.getToggleState())
            setPreRenderEnabled (false);   // pre-render only exists in file mode
        if (currentSourceMode() != srcFile && gpuFxButton.getToggleState())
            setGpuFxEnabled (false);       // GPU FX transforms the playable file
        applyBackendForMode (currentSourceMode());
        rebuildConnections();
        applyModePreset();
        switch (currentSourceMode())
        {
            case srcInstrument: setStatus (instrumentNode != nullptr ? "Source: VSTi -> FX"
                                                                     : "Source: VSTi (load one first)"); break;
            case srcFile:       setStatus (filePlayer->hasFile() ? "Source: file player -> FX"
                                                                 : "Source: file player (open a file)"); break;
            default:            setStatus ("Source: live input -> FX"); break;
        }
    };

    // --- auto backend: keep the crash-prone ASIO driver out of the hot path
    //     whenever latency does not matter (file playback / pre-render). ---
    addAndMakeVisible (autoBackendButton);
    autoBackendButton.setTooltip ("Switch the audio backend with the source: WASAPI for file playback "
                                  "(latency is irrelevant there), ASIO only for live/VSTi.");
    autoBackendButton.setToggleState (autoBackendFile().existsAsFile()
                                          ? autoBackendFile().loadFileAsString().trim() == "1"
                                          : true,   // default ON
                                      juce::dontSendNotification);
    autoBackendButton.onClick = [this]
    {
        autoBackendFile().replaceWithText (autoBackendButton.getToggleState() ? "1" : "0");
        applyBackendForMode (currentSourceMode());
    };

    // --- file player transport ---
    playButton.onClick = [this]
    {
        auto& t = filePlayer->transport;
        if (! filePlayer->hasFile()) { setStatus ("No audio file loaded."); return; }
        if (t.isPlaying())
            t.stop();
        else
        {
            if (t.hasStreamFinished() || t.getCurrentPosition() >= t.getLengthInSeconds() - 0.05)
                t.setPosition (0.0);
            t.start();
        }
    };
    stopButton.onClick = [this]
    {
        filePlayer->transport.stop();
        filePlayer->transport.setPosition (0.0);
    };
    loopButton.onClick = [this]
    {
        filePlayer->setLooping (loopButton.getToggleState());
        if (cacheSource != nullptr)
            cacheSource->setLooping (loopButton.getToggleState());
    };
    openFileButton.onClick = [this] { openAudioFileDialog(); };

    addAndMakeVisible (preRenderButton);
    preRenderButton.setTooltip ("Render the file through the FX chain ahead of playback; the audio thread only streams RAM.");
    preRenderButton.onClick = [this] { setPreRenderEnabled (preRenderButton.getToggleState()); };

    renderLabel.setJustificationType (juce::Justification::centredLeft);
    renderLabel.setColour (juce::Label::textColourId, juce::Colours::orange);
    renderLabel.setText ("PRE-RENDER off", juce::dontSendNotification);
    addAndMakeVisible (renderLabel);

    // --- GPU FX (gpufx worker transforms the playable file) ---
    addAndMakeVisible (gpuFxButton);
    gpuFxButton.setTooltip ("Render the file through the gpufx worker (spectral rebuild on the GPU); "
                            "knob changes re-render and hot-swap at the playback position.");
    gpuFxButton.onClick = [this] { setGpuFxEnabled (gpuFxButton.getToggleState()); };

    gpuStatusLabel.setJustificationType (juce::Justification::centredLeft);
    gpuStatusLabel.setColour (juce::Label::textColourId, juce::Colours::mediumpurple);
    gpuStatusLabel.setText ("GPU FX off", juce::dontSendNotification);
    addAndMakeVisible (gpuStatusLabel);

    addAndMakeVisible (gpuViewport);
    gpuViewport.setViewedComponent (&gpuPanelHolder, false);
    gpuViewport.setScrollBarsShown (true, false);
    gpuViewport.setScrollBarThickness (12);

    juce::Component::SafePointer<MainComponent> weakThis (this);
    gpuWorker.onSchemaReady = [weakThis] (juce::var schema)
    {
        if (weakThis != nullptr)
            weakThis->buildGpuPanel (schema);
    };
    gpuWorker.onRenderDone = [weakThis] (bool ok, juce::String info, juce::File in, juce::File out)
    {
        if (weakThis != nullptr)
            weakThis->handleGpuRenderDone (ok, info, in, out);
    };

    posSlider.setSliderStyle (juce::Slider::LinearHorizontal);
    posSlider.setTextBoxStyle (juce::Slider::NoTextBox, true, 0, 0);
    posSlider.setRange (0.0, 1.0);
    posSlider.onValueChange = [this]
    {
        // Only fires for user gestures: the timer updates with dontSendNotification.
        if (filePlayer->hasFile())
            filePlayer->transport.setPosition (posSlider.getValue());
    };
    addAndMakeVisible (posSlider);

    timeLabel.setJustificationType (juce::Justification::centredRight);
    timeLabel.setColour (juce::Label::textColourId, juce::Colours::lightgrey);
    timeLabel.setText ("--:-- / --:--", juce::dontSendNotification);
    addAndMakeVisible (timeLabel);

    fileLabel.setJustificationType (juce::Justification::centredLeft);
    fileLabel.setColour (juce::Label::textColourId, juce::Colours::khaki);
    fileLabel.setText ("No audio file loaded", juce::dontSendNotification);
    addAndMakeVisible (fileLabel);

    instLabel.setJustificationType (juce::Justification::centredLeft);
    instLabel.setColour (juce::Label::textColourId, juce::Colours::lightgreen);
    instLabel.setText ("No instrument loaded", juce::dontSendNotification);
    addAndMakeVisible (instLabel);

    // --- MIDI bounce (Phase C: MIDI file -> VSTi offline bounce -> file player) ---
    // One MIDI home next to the exe: recorded takes land there and the open
    // dialog starts there, so play -> auto-save -> bounce is one folder.
    midiFolder = juce::File::getSpecialLocation (juce::File::currentExecutableFile)
                     .getParentDirectory().getChildFile ("MIDI");
    midiFolder.createDirectory();
    if (! midiFolder.isDirectory())
    {
        midiFolder = appDir().getChildFile ("MIDI");   // exe dir not writable - unlikely here
        midiFolder.createDirectory();
    }
    midiRecorder.setDirectory (midiFolder);

    openMidiButton.setTooltip ("Bounce a MIDI file through the loaded VSTi (faster than realtime) "
                               "and play the result on the file player - GPU FX / FX / PRE-RENDER "
                               "all apply. VSTi knob changes re-bounce and hot-swap. "
                               "Opens in " + midiFolder.getFullPathName());
    openMidiButton.onClick = [this] { openMidiFileDialog(); };

    addAndMakeVisible (midiRecButton);
    midiRecButton.setTooltip ("Dashcam MIDI capture: a take opens on the first note-on and auto-saves "
                              "to " + midiFolder.getFullPathName() + " after "
                              + juce::String ((int) MidiTakeRecorder::idleCloseSeconds)
                              + " s of silence. Takes with fewer than "
                              + juce::String (MidiTakeRecorder::minNoteOns) + " notes are discarded.");
    midiRecButton.setToggleState (midiRecFile().existsAsFile()
                                      ? midiRecFile().loadFileAsString().trim() == "1"
                                      : true,   // default ON - noodling is never lost
                                  juce::dontSendNotification);
    midiRecorder.setEnabled (midiRecButton.getToggleState());
    midiRecButton.onClick = [this]
    {
        const bool on = midiRecButton.getToggleState();
        midiRecFile().replaceWithText (on ? "1" : "0");
        midiRecorder.setEnabled (on);
        if (! on)
        {
            const auto saved = midiRecorder.closeAndSave();   // keep what was played
            if (saved != juce::File())
                setStatus ("MIDI take saved: " + saved.getFileName());
        }
    };

    // MPE: channels always pass through untouched; this switch additionally
    // sends a lower-zone setup (live) and prepends it to files that lack one.
    mpeButton.setTooltip ("MPE instrument mode. Sends the MPE lower-zone setup (15 members, +/-48 st per-note bend, "
                          "+/-2 st master) to the loaded VSTi, and adds it to MIDI files that carry none before "
                          "the bounce. Channels, per-note bend, pressure and slide are never touched - except in "
                          "one case: a ONE-channel file with pitch bend gets each note on its own channel and the "
                          "bend goes to the highest sounding note only (a higher note-on takes over as top and the "
                          "old top's bend returns to centre). File bounce / file play only, not live keys.");
    mpeButton.setToggleState (mpeFile().existsAsFile() && mpeFile().loadFileAsString().trim() == "1",
                              juce::dontSendNotification);
    mpeConfig.enabled = mpeButton.getToggleState();
    mpeButton.onClick = [this] { setMpeEnabled (mpeButton.getToggleState()); };

    midiStatusLabel.setJustificationType (juce::Justification::centredLeft);
    midiStatusLabel.setColour (juce::Label::textColourId, juce::Colours::skyblue);
    midiStatusLabel.setText ("MIDI: none (bounces thru the VSTi to the file player)",
                             juce::dontSendNotification);
    addAndMakeVisible (midiStatusLabel);

    bounceEngine.onDone = [safeThis = juce::Component::SafePointer<MainComponent> (this)]
                          (bool ok, juce::File out, juce::String info)
    {
        if (safeThis != nullptr)
            safeThis->handleBounceDone (ok, out, info);
    };

    for (auto* l : { &midiOutLabel, &inputPairLabel, &recentLabel })
    {
        l->setJustificationType (juce::Justification::centredRight);
        addAndMakeVisible (*l);
    }
    addAndMakeVisible (midiOutCombo);
    addAndMakeVisible (inputPairCombo);
    addAndMakeVisible (recentCombo);

    inputPairCombo.addItem ("1 / 2", 1);
    inputPairCombo.addItem ("3 / 4", 2);
    inputPairCombo.addItem ("5 / 6", 3);
    inputPairCombo.addItem ("7 / 8", 4);
    {   // live input pair: remembered; 1/2 when nothing was saved
        const int saved = inputPairFile().existsAsFile() ? inputPairFile().loadFileAsString().trim().getIntValue() : 1;
        const int id = juce::jlimit (1, 4, saved);
        inputPairCombo.setSelectedId (id, juce::dontSendNotification);
        inputPairStart = (id - 1) * 2;
    }
    inputPairCombo.onChange = [this]
    {
        inputPairStart = (inputPairCombo.getSelectedId() - 1) * 2;
        inputPairFile().replaceWithText (juce::String (inputPairCombo.getSelectedId()));
        rebuildConnections();
    };

    midiOutCombo.onChange = [this]
    {
        const auto id = midiOutCombo.getSelectedId();
        if (id <= 0)
        {
            const juce::ScopedLock sl (midiOutLock);
            midiOut.reset();
            midiOutFile().replaceWithText ({});
            return;
        }
        auto devices = juce::MidiOutput::getAvailableDevices();
        if (id - 1 < devices.size())
        {
            openMidiOut (devices[id - 1].identifier);
            midiOutFile().replaceWithText (devices[id - 1].name);
        }
    };
    recentCombo.onChange = [this]
    {
        const int idx = recentCombo.getSelectedId() - 1;
        auto types = knownPlugins.getTypes();
        if (idx >= 0 && idx < types.size())
            loadPluginFromDescription (types[idx], types[idx].isInstrument);
    };

    pluginLabel.setJustificationType (juce::Justification::centredLeft);
    pluginLabel.setColour (juce::Label::textColourId, juce::Colours::aqua);
    addAndMakeVisible (pluginLabel);

    statusLabel.setJustificationType (juce::Justification::centredLeft);
    statusLabel.setColour (juce::Label::textColourId, juce::Colours::grey);
    addAndMakeVisible (statusLabel);

    refreshMidiOutList();
    refreshRecentList();
    if (auto* dev = deviceManager.getCurrentAudioDevice())
        setStatus ("Ready. Audio: " + deviceManager.getCurrentAudioDeviceType() + " / " + dev->getName()
                   + ", live input " + inputPairCombo.getText() + ".");
    else
        setStatus ("Ready - no audio device opened. Open Audio/MIDI Settings.");
    pluginLabel.setText ("No FX loaded (source -> output monitor)", juce::dontSendNotification);

    // If the last session ended on the other backend (e.g. closed in file/WASAPI
    // mode), realign the device with the initial source mode.
    applyBackendForMode (currentSourceMode());

    // --- AI control: line-JSON on localhost (docs/CONTROL.md, tools/tb.py) ---
    controlPort = controlPortFile().existsAsFile() ? controlPortFile().loadFileAsString().trim().getIntValue() : 0;
    if (controlPort <= 0 || controlPort > 65535)
        controlPort = 47213;
    if (! controlServer.start (controlPort))
    {
        controlPort = 0;
        setStatus ("AI control port is busy - control server not started.");
    }

    startTimerHz (10);
    applyModePreset();
    setSize (960, 880 + mixerHeight);   // flow-diagram layout: SOURCE / PROCESS / FX+OUT boxes
    if (pendingStartupNote.isNotEmpty())
        setStatus (pendingStartupNote);
}

MainComponent::~MainComponent()
{ setLookAndFeel (nullptr);
    soundDiag.event ("app closing");
    soundDiag.stop();
    saveTracks();
    mixerPanel = nullptr;
    stopTimer();
    controlServer.stop();
    midiScheduler.stop();
    if (outputTap != nullptr)
        outputTap->stopRecording();
    gpuWorker.shutdown();
    renderEngine.stopRender();
    bounceEngine.stopBounce();
    if (effectNode != nullptr)
        effectNode->getProcessor()->removeListener (this);
    if (instrumentNode != nullptr)
        instrumentNode->getProcessor()->removeListener (this);
    editorWindow = nullptr;
    instEditorWindow = nullptr;
    for (auto& e : extraInst) { e.editor = nullptr; if (e.node != nullptr) e.node->getProcessor()->removeListener (this); }
    for (auto& sl : insertSlot) { sl.editor = nullptr; if (sl.node != nullptr) sl.node->getProcessor()->removeListener (this); }
    for (auto& sl : busSlot)    { sl.editor = nullptr; if (sl.node != nullptr) sl.node->getProcessor()->removeListener (this); }
    deviceManager.removeMidiInputDeviceCallback ({}, this);
    midiRecorder.closeAndSave();   // an open take survives app close
    deviceManager.removeAudioCallback (&player);
    deviceManager.removeChangeListener (this);
    player.setProcessor (nullptr);

    saveBackendSnapshot();
    if (auto xml = deviceManager.createStateXml())
        xml->writeTo (audioStateFile());

    // Close the MIDI inputs here, while the device manager is whole, and only after its state is saved (the
    // state lists the open ones). Its destructor would close them after its MIDI callback lock is gone, and a
    // message that arrives while an input is closing enters that dead lock: the crash on quit.
    for (const auto& dev : juce::MidiInput::getAvailableDevices())
        deviceManager.setMidiInputDeviceEnabled (dev.identifier, false);

    const juce::ScopedLock sl (midiOutLock);
    midiOut.reset();
}

//==============================================================================
juce::File MainComponent::appDir() const
{
    auto dir = juce::File::getSpecialLocation (juce::File::userApplicationDataDirectory)
                   .getChildFile ("VstTestBench");
    dir.createDirectory();
    return dir;
}
juce::File MainComponent::cacheFile()      const { return appDir().getChildFile ("known_plugins.xml"); }
juce::File MainComponent::audioStateFile() const { return appDir().getChildFile ("audio_settings.xml"); }
juce::File MainComponent::lastDirFile()    const { return appDir().getChildFile ("last_audio_dir.txt"); }
juce::File MainComponent::midiRecFile()    const { return appDir().getChildFile ("midi_rec.txt"); }
juce::File MainComponent::autoBackendFile() const { return appDir().getChildFile ("auto_backend.txt"); }
juce::File MainComponent::inputPairFile()   const { return appDir().getChildFile ("live_input_pair.txt"); }
juce::File MainComponent::midiOutFile()     const { return appDir().getChildFile ("midi_out.txt"); }
juce::File MainComponent::midiThruFile()    const { return appDir().getChildFile ("midi_thru.txt"); }
juce::File MainComponent::mpeFile()         const { return appDir().getChildFile ("mpe_mode.txt"); }
juce::File MainComponent::tracksFile()      const { return appDir().getChildFile ("tracks.json"); }
juce::File MainComponent::controlPortFile() const { return appDir().getChildFile ("control_port.txt"); }

// The saved setup can name a device that is no longer there; JUCE then opens
// nothing (or the same absent ASIO driver) and the bench runs silent with no
// error. Fall back to the system default output (Windows Audio) instead.
bool MainComponent::ensureOutputDevice()
{
    auto* dev = deviceManager.getCurrentAudioDevice();
    if (dev != nullptr && dev->isOpen() && dev->getActiveOutputChannels().countNumberOfSetBits() > 0)
        return true;
    for (auto* type : deviceManager.getAvailableDeviceTypes())
        if (type->getTypeName() == "Windows Audio")
        {
            deviceManager.setCurrentAudioDeviceType ("Windows Audio", true);   // its default device
            break;
        }
    dev = deviceManager.getCurrentAudioDevice();
    setStatus (dev != nullptr ? "Saved audio device not available - using " + dev->getName()
                              : juce::String ("No audio device could be opened."));
    return dev != nullptr;
}

juce::File MainComponent::backendStateFile (const juce::String& typeName) const
{
    const auto slug = typeName.replaceCharacter (' ', '_')
                              .retainCharacters ("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_");
    return appDir().getChildFile ("audio_settings_" + slug + ".xml");
}

void MainComponent::saveBackendSnapshot()
{
    if (auto xml = deviceManager.createStateXml())
        xml->writeTo (backendStateFile (deviceManager.getCurrentAudioDeviceType()));
}

//==============================================================================
// Latency only matters when the source is live; file playback streams a file
// (or the pre-render cache), so it can run on WASAPI and keep the ASIO driver
// untouched. Each backend's exact device setup is snapshotted so switching
// back restores it (ASIO input pair 3/4, buffer size, ...).
void MainComponent::applyBackendForMode (int mode)
{
    if (! autoBackendButton.getToggleState())
        return;

    const juce::String want = (mode == srcFile) ? "Windows Audio" : "ASIO";
    if (deviceManager.getCurrentAudioDeviceType() == want)
        return;

    bool available = false;
    for (auto* type : deviceManager.getAvailableDeviceTypes())
        if (type->getTypeName() == want)
            { available = true; break; }

    if (! available)
    {
        setStatus ("Backend " + want + " not available - staying on "
                   + deviceManager.getCurrentAudioDeviceType());
        return;
    }

    saveBackendSnapshot();   // remember the outgoing backend's setup

    const bool wasPlaying = filePlayer->transport.isPlaying();
    filePlayer->transport.stop();

    std::unique_ptr<juce::XmlElement> snap (juce::XmlDocument::parse (backendStateFile (want)));
    if (snap != nullptr)
        deviceManager.initialise (8, 2, snap.get(), true);
    else
        deviceManager.setCurrentAudioDeviceType (want, true);   // first time: default device

    ensureOutputDevice();
    rebuildConnections();

    // The device (and possibly its sample rate) changed under the cache.
    if (preRenderActive())
        beginPreRender();

    if (wasPlaying)
        filePlayer->transport.start();

    auto* dev = deviceManager.getCurrentAudioDevice();
    setStatus ("Audio backend -> " + want
               + (dev != nullptr ? " (" + dev->getName() + ")" : juce::String (" - no device opened!")));
}

juce::AudioPluginFormat* MainComponent::vst3Format() const
{
    for (auto* f : formatManager.getFormats())
        if (f->getName().containsIgnoreCase ("VST3"))
            return f;
    return nullptr;
}

int MainComponent::currentSourceMode() const
{
    const int id = sourceCombo.getSelectedId();
    return id > 0 ? id : (int) srcLive;
}

void MainComponent::setStatus (const juce::String& s)
{
    soundDiag.event ("status: " + s);
    statusLabel.setText (s, juce::dontSendNotification);
}

//==============================================================================
void MainComponent::loadKnownPlugins()
{
    if (auto xml = juce::XmlDocument::parse (cacheFile()))
        knownPlugins.recreateFromXml (*xml);

    // The bench died while a folder scan was loading this module (scanNextInQueue writes the path first):
    // never load it again on a scan; "Retry the skipped" in the scan menu takes it off the list.
    const auto pedal = scanPedalFile();
    if (pedal.existsAsFile())
    {
        const auto crashed = pedal.loadFileAsString().trim();
        pedal.deleteFile();
        if (crashed.isNotEmpty())
        {
            knownPlugins.addToBlacklist (crashed);
            saveKnownPlugins();
            pendingStartupNote = "Last folder scan crashed in " + juce::File (crashed).getFileName() + ": it is skipped from now on.";
        }
    }

    // A plug-in that moved or was installed twice (a nested copy: Flesh808.vst3\Flesh808.vst3) leaves entries whose file is gone;
    // a lookup by name would pick the first one and fail with "No compatible plug-in format exists". Drop them.
    auto types = knownPlugins.getTypes();
    bool pruned = false;
    for (const auto& t : types)
        if (juce::File::isAbsolutePath (t.fileOrIdentifier) && ! juce::File (t.fileOrIdentifier).exists())
        {
            knownPlugins.removeType (t);
            pruned = true;
        }
    if (pruned)
        saveKnownPlugins();
}

void MainComponent::saveKnownPlugins()
{
    if (auto xml = knownPlugins.createXml())
        xml->writeTo (cacheFile());
}

//==============================================================================
juce::File MainComponent::scanPedalFile() const { return appDir().getChildFile ("scanning_now.txt"); }

namespace
{
    // The cache may hold the binary inside a bundle (X.vst3\Contents\x86_64-win\X.vst3) where the folder listing
    // has the bundle (X.vst3): compare both as the bundle path, case-insensitively.
    juce::String bundleKey (const juce::String& path)
    {
        auto p = juce::File (path).getFullPathName().toLowerCase();
        const int c = p.indexOf ("\\contents\\");
        return c > 0 && p.substring (0, c).endsWith (".vst3") ? p.substring (0, c) : p;
    }
}

std::vector<pluginfolders::Bundle> MainComponent::folderBundles (std::set<juce::String>& knownOut)
{
    std::map<juce::String, juce::String> cachedMaker;
    for (const auto& t : knownPlugins.getTypes())
    {
        const auto key = bundleKey (t.fileOrIdentifier);
        knownOut.insert (key);
        if (t.manufacturerName.trim().isNotEmpty())
            cachedMaker.emplace (key, pluginfolders::tidyMaker (t.manufacturerName));
    }
    auto bundles = pluginfolders::listBundles (vst3Folder());
    for (auto& b : bundles)
    {
        const auto it = cachedMaker.find (bundleKey (b.path));
        if (it != cachedMaker.end()) b.maker = it->second;
    }
    pluginfolders::mergeMakerNames (bundles);
    std::stable_sort (bundles.begin(), bundles.end(), [] (const pluginfolders::Bundle& a, const pluginfolders::Bundle& b)
                      { return a.maker.compareIgnoreCase (b.maker) < 0; });
    return bundles;
}

std::vector<MainComponent::MakerCount> MainComponent::makerCounts()
{
    std::set<juce::String> known;
    const auto bundles = folderBundles (known);
    std::set<juce::String> skipped;
    for (const auto& b : knownPlugins.getBlacklistedFiles())
        skipped.insert (bundleKey (b));

    std::vector<MakerCount> result;
    for (const auto& b : bundles)
    {
        if (result.empty() || result.back().maker != b.maker)
            result.push_back ({ b.maker });
        auto& m = result.back();
        const auto key = bundleKey (b.path);
        ++m.files;
        if (known.count (key) != 0)        ++m.known;
        else if (skipped.count (key) != 0) ++m.skipped;
        else                               ++m.fresh;
    }
    return result;
}

bool MainComponent::startMakerScan (const juce::String& maker, bool retrySkipped, juce::String& error)
{
    if (makerScan.running) { error = "a scan of " + makerScan.maker + " is still running"; return false; }
    if (vst3Format() == nullptr) { error = "VST3 format not available"; return false; }

    std::set<juce::String> known;
    const auto bundles = folderBundles (known);
    const auto blacklist = knownPlugins.getBlacklistedFiles();
    const auto blacklisted = [&blacklist] (const juce::String& path) -> juce::String
    {
        for (const auto& b : blacklist)
            if (bundleKey (b) == bundleKey (path)) return b;
        return {};
    };

    MakerScan job;
    job.maker = maker;
    bool makerExists = false;
    for (const auto& b : bundles)
    {
        if (b.maker != maker) continue;
        makerExists = true;
        if (known.count (bundleKey (b.path)) != 0) continue;
        const auto entry = blacklisted (b.path);
        if (entry.isNotEmpty() != retrySkipped) continue;   // a normal scan takes the new files, a retry only the skipped ones
        if (retrySkipped) knownPlugins.removeFromBlacklist (entry);
        job.queue.add (b.path);
    }
    if (! makerExists) { error = "no maker \"" + maker + "\" in " + vst3Folder().getFullPathName(); return false; }
    if (job.queue.isEmpty()) { error = "nothing to scan for " + maker + (retrySkipped ? " (no skipped files)" : " (all scanned)"); return false; }

    job.total = job.queue.size();
    job.running = true;
    makerScan = job;
    setStatus ("Scanning " + maker + ": 0 / " + juce::String (job.total));
    juce::MessageManager::callAsync ([safe = juce::Component::SafePointer<MainComponent> (this)]
                                     { if (safe != nullptr) safe->scanNextInQueue(); });
    return true;
}

void MainComponent::scanNextInQueue()
{
    // One module per message-loop turn, so the window repaints and the control server answers between files
    // (a single big module still blocks while it loads: Waves 17.1 takes 2-3 minutes).
    auto& job = makerScan;
    if (! job.running)
        return;
    if (job.queue.isEmpty())
    {
        job.running = false;
        job.current.clear();
        saveKnownPlugins();
        refreshRecentList();
        job.note = job.maker + ": " + juce::String (job.added.size()) + " files, " + juce::String (job.classes) + " plug-ins added"
                 + (job.empty.isEmpty() ? juce::String() : ", " + juce::String (job.empty.size()) + " with no plug-in (skipped)");
        setStatus ("Scan done. " + job.note);
        return;
    }

    const auto path = job.queue[0];
    job.queue.remove (0);
    job.current = path;
    setStatus ("Scanning " + job.maker + ": " + juce::String (job.done + 1) + " / " + juce::String (job.total)
               + "  " + juce::File (path).getFileName());

    // written BEFORE the module's code runs, deleted after it returned
    scanPedalFile().replaceWithText (path);

    juce::OwnedArray<juce::PluginDescription> found;
    knownPlugins.scanAndAddFile (path, true, found, *vst3Format());
    scanPedalFile().deleteFile();

    if (found.isEmpty())
    {
        // no class (an old Waves shell with nothing installed, a broken bundle): do not load it on every scan
        knownPlugins.addToBlacklist (path);
        job.empty.add (path);
    }
    else
    {
        job.added.add (path);
        job.classes += found.size();
    }
    ++job.done;
    saveKnownPlugins();   // a crash on the next file keeps what this one found

    juce::MessageManager::callAsync ([safe = juce::Component::SafePointer<MainComponent> (this)]
                                     { if (safe != nullptr) safe->scanNextInQueue(); });
}

juce::var MainComponent::makerScanStatus() const
{
    const auto& job = makerScan;
    auto* o = new juce::DynamicObject();
    o->setProperty ("running", job.running);
    o->setProperty ("maker", job.maker);
    o->setProperty ("done", job.done);
    o->setProperty ("total", job.total);
    o->setProperty ("current", job.current);
    o->setProperty ("files_added", job.added.size());
    o->setProperty ("plugins_added", job.classes);
    juce::Array<juce::var> empty;
    for (const auto& p : job.empty) empty.add (p);
    o->setProperty ("empty", empty);
    o->setProperty ("note", job.note);
    return juce::var (o);
}

void MainComponent::refreshRecentList()
{
    recentCombo.clear (juce::dontSendNotification);
    auto types = knownPlugins.getTypes();
    // Item ids stay "index in getTypes() + 1" (onChange reads them that way); only the display order changes:
    // grouped by manufacturer, then by name, so the classes of one shell (Waves) sit together under one heading.
    juce::Array<int> order;
    for (int i = 0; i < types.size(); ++i)
        order.add (i);
    std::sort (order.begin(), order.end(), [&types] (int a, int b)
    {
        const auto ma = pluginfolders::tidyMaker (types[a].manufacturerName).toLowerCase(), mb = pluginfolders::tidyMaker (types[b].manufacturerName).toLowerCase();
        if (ma != mb) return ma < mb;
        return types[a].name.compareNatural (types[b].name) < 0;
    });
    juce::String lastMaker = "\x01";
    for (const int i : order)
    {
        if (pluginfolders::tidyMaker (types[i].manufacturerName) != lastMaker)
        {
            lastMaker = pluginfolders::tidyMaker (types[i].manufacturerName);
            recentCombo.addSectionHeading (lastMaker.isNotEmpty() ? lastMaker : juce::String ("(unknown maker)"));
        }
        recentCombo.addItem ((types[i].isInstrument ? "[inst] " : "[fx] ") + types[i].name, i + 1);
    }
    recentCombo.setTextWhenNothingSelected (types.isEmpty() ? "(none cached yet)"
                                                            : "select cached plugin...");
}

void MainComponent::refreshMidiOutList()
{
    midiOutCombo.clear (juce::dontSendNotification);
    midiOutCombo.addItem ("(none)", -1);
    auto devices = juce::MidiOutput::getAvailableDevices();
    const auto remembered = midiOutFile().existsAsFile() ? midiOutFile().loadFileAsString().trim() : juce::String();
    for (int i = 0; i < devices.size(); ++i)
    {
        midiOutCombo.addItem (devices[i].name, i + 1);
        if (remembered.isNotEmpty() && devices[i].name == remembered)
            midiOutCombo.setSelectedId (i + 1, juce::sendNotificationSync);
    }
    if (midiOutCombo.getSelectedId() == 0)
        midiOutCombo.setSelectedId (-1, juce::dontSendNotification);
}

void MainComponent::openMidiOut (const juce::String& identifier)
{
    auto opened = juce::MidiOutput::openDevice (identifier);
    const juce::ScopedLock sl (midiOutLock);
    midiOut = std::move (opened);
    setStatus (midiOut != nullptr ? "MIDI out opened: " + midiOut->getName()
                                  : "Failed to open MIDI out.");
}

//==============================================================================
void MainComponent::showAudioSettings()
{
    auto selector = std::make_unique<juce::AudioDeviceSelectorComponent> (
        deviceManager,
        0, 8,      // min / max input channels
        0, 2,      // min / max output channels
        true,      // show MIDI inputs
        false,     // show MIDI outputs (MIDI out has its own combo)
        false,     // channels as stereo pairs -> false so 3/4 are individually selectable
        false);    // hide advanced
    selector->setSize (450, 480);

    juce::DialogWindow::LaunchOptions o;
    o.content.setOwned (selector.release());
    o.dialogTitle = "Audio / MIDI Settings";
    o.dialogBackgroundColour = juce::Colours::darkgrey;
    o.escapeKeyTriggersCloseButton = true;
    o.useNativeTitleBar = true;
    o.resizable = true;
    o.launchAsync();
}

//==============================================================================
juce::PopupMenu MainComponent::buildPluginMenu (bool asInstrument, std::shared_ptr<juce::Array<juce::PluginDescription>>& typesOut)
{
    // A menu of the plug-ins already known (one entry per class, so every plug-in inside a Waves shell is its own
    // entry), grouped by maker; the file dialog is the last item. The file dialog alone could only show files, and a
    // shell is one file for hundreds of plug-ins.
    auto types = std::make_shared<juce::Array<juce::PluginDescription>>();
    typesOut = types;
    for (const auto& t : knownPlugins.getTypes())
        if (t.isInstrument == asInstrument)
            types->add (t);
    std::sort (types->begin(), types->end(), [] (const juce::PluginDescription& a, const juce::PluginDescription& b)
    {
        const auto ma = pluginfolders::tidyMaker (a.manufacturerName).toLowerCase(), mb = pluginfolders::tidyMaker (b.manufacturerName).toLowerCase();
        if (ma != mb) return ma < mb;
        const int c = a.name.compareNatural (b.name);
        return c != 0 ? c < 0 : a.fileOrIdentifier > b.fileOrIdentifier;   // newest shell version first
    });

    const auto label = [&types] (int i)
    {
        // the same class name in two files (two WaveShell versions): say which file
        const auto& d = types->getReference (i);
        const bool dup = (i > 0 && types->getReference (i - 1).name == d.name && pluginfolders::tidyMaker (types->getReference (i - 1).manufacturerName) == pluginfolders::tidyMaker (d.manufacturerName))
                      || (i + 1 < types->size() && types->getReference (i + 1).name == d.name && pluginfolders::tidyMaker (types->getReference (i + 1).manufacturerName) == pluginfolders::tidyMaker (d.manufacturerName));
        return dup ? d.name + "   (" + juce::File (d.fileOrIdentifier).getFileNameWithoutExtension() + ")" : d.name;
    };

    juce::PopupMenu menu;
    menu.addSectionHeader (asInstrument ? "Load an instrument" : "Load an effect");
    for (int i = 0; i < types->size();)
    {
        const auto maker = pluginfolders::tidyMaker (types->getReference (i).manufacturerName);
        int end = i;
        while (end < types->size() && pluginfolders::tidyMaker (types->getReference (end).manufacturerName) == maker)
            ++end;

        juce::PopupMenu makerMenu;
        if (end - i <= 40)
        {
            for (int k = i; k < end; ++k)
                makerMenu.addItem (k + 1, label (k));
        }
        else
        {
            // a large shell (Waves: 600+) gets one sub-menu per first letter so the menu fits on screen
            juce::PopupMenu sub;
            juce::juce_wchar letter = 0;
            for (int k = i; k < end; ++k)
            {
                const auto first = juce::CharacterFunctions::toUpperCase (types->getReference (k).name[0]);
                if (first != letter && sub.getNumItems() > 0)
                {
                    makerMenu.addSubMenu (juce::String::charToString (letter), sub);
                    sub = juce::PopupMenu();
                }
                letter = first;
                sub.addItem (k + 1, label (k));
            }
            if (sub.getNumItems() > 0)
                makerMenu.addSubMenu (juce::String::charToString (letter), sub);
        }
        menu.addSubMenu ((maker.isNotEmpty() ? maker : juce::String ("(unknown maker)"))
                         + "  (" + juce::String (end - i) + ")", makerMenu);
        i = end;
    }
    if (types->isEmpty())
        menu.addItem (-1, "(no plug-ins scanned yet)", false);
    menu.addSeparator();
    menu.addItem (browseId, "Browse .vst3 file...");

    // Scan the VST3 folder, one maker per click (see makerCounts / startMakerScan)
    juce::PopupMenu scanMenu;
    menuMakers.clear();
    if (makerScan.running)
        scanMenu.addItem (-1, "Scanning " + makerScan.maker + ": " + juce::String (makerScan.done) + " / "
                              + juce::String (makerScan.total), false);
    else
    {
        for (const auto& m : makerCounts())
        {
            const int idx = (int) menuMakers.size();
            menuMakers.push_back (m.maker);
            juce::String text = m.maker + "   (" + juce::String (m.files) + " files";
            if (m.known   > 0) text << ", " << m.known << " scanned";
            if (m.fresh   > 0) text << ", " << m.fresh << " new";
            if (m.skipped > 0) text << ", " << m.skipped << " skipped";
            text << ")";
            if (m.skipped > 0)
            {
                juce::PopupMenu one;
                one.addItem (scanBaseId + idx, "Scan the " + juce::String (m.fresh) + " new", m.fresh > 0);
                one.addItem (retryBaseId + idx, "Retry the " + juce::String (m.skipped) + " skipped (crashed or empty before)");
                scanMenu.addSubMenu (text, one);
            }
            else
                scanMenu.addItem (scanBaseId + idx, text, m.fresh > 0);
        }
    }
    menu.addSubMenu ("Scan VST3 folder by maker", scanMenu);

    return menu;
}

void MainComponent::loadPluginDialog (bool asInstrument, int track)
{
    std::shared_ptr<juce::Array<juce::PluginDescription>> types;
    auto menu = buildPluginMenu (asInstrument, types);
    menu.showMenuAsync (juce::PopupMenu::Options(),
        [safe = juce::Component::SafePointer<MainComponent> (this), types, asInstrument, track] (int result)
        {
            if (safe == nullptr || result == 0) return;
            if (result == browseId) { safe->browsePluginFile (asInstrument, track); return; }
            if (result >= scanBaseId)
            {
                const bool retry = result >= retryBaseId;
                const int idx = result - (retry ? retryBaseId : scanBaseId);
                juce::String error;
                if (idx >= 0 && idx < (int) safe->menuMakers.size()
                    && ! safe->startMakerScan (safe->menuMakers[(size_t) idx], retry, error))
                    safe->setStatus (error);
                return;
            }
            if (result > 0 && result <= types->size())
                safe->loadPluginFromDescription (types->getReference (result - 1), asInstrument, track);
        });
}

void MainComponent::browsePluginFile (bool asInstrument, int track)
{
    auto chooser = std::make_shared<juce::FileChooser> (
        asInstrument ? "Select a VST3 instrument" : "Select a VST3 effect",
        juce::File ("C:/Program Files/Common Files/VST3"),
        "*.vst3");

    chooser->launchAsync (juce::FileBrowserComponent::openMode
                          | juce::FileBrowserComponent::canSelectFiles
                          | juce::FileBrowserComponent::canSelectDirectories,
        [this, chooser, asInstrument, track] (const juce::FileChooser& fc)
        {
            auto file = fc.getResult();
            if (file == juce::File{}) return;

            auto* fmt = vst3Format();
            if (fmt == nullptr) { setStatus ("VST3 format not available."); return; }

            setStatus ("Scanning " + file.getFileName() + " ...");
            const auto found = typesInFile (file.getFullPathName());

            if (found.isEmpty())
                setStatus ("No plugin found in " + file.getFileName());
            else if (found.size() == 1)
                loadPluginFromDescription (found.getReference (0), asInstrument, track);
            else
                choosePluginClass (found, asInstrument, track);   // a shell (Waves): one module, many plug-ins
        });
}

juce::Array<juce::PluginDescription> MainComponent::typesInFile (const juce::String& path)
{
    juce::Array<juce::PluginDescription> result;
    auto* fmt = vst3Format();
    if (fmt == nullptr)
        return result;

    // scanAndAddFile adds every class of the module to the cache; with dontRescan it returns the cached classes
    // of a file it has already seen. Earlier versions of this host took only the first one, which for a Waves
    // shell meant "Waves Stream Send Stereo" whatever was asked for.
    juce::OwnedArray<juce::PluginDescription> found;
    knownPlugins.scanAndAddFile (path, true, found, *fmt);
    if (found.isEmpty())
    {
        // the cache stores the path as JUCE wrote it at scan time; a request may spell it differently
        const juce::File wanted (path);
        for (const auto& t : knownPlugins.getTypes())
            if (juce::File (t.fileOrIdentifier) == wanted)
                result.add (t);
    }
    for (auto* d : found)
        result.add (*d);
    saveKnownPlugins();
    refreshRecentList();

    std::sort (result.begin(), result.end(), [] (const juce::PluginDescription& a, const juce::PluginDescription& b)
               { return a.name.compareNatural (b.name) < 0; });
    return result;
}

const juce::PluginDescription* MainComponent::pickType (const juce::Array<juce::PluginDescription>& types,
                                                        const juce::String& name, const juce::String& uid, bool wantInst)
{
    if (uid.isNotEmpty())
    {
        for (const auto& t : types)
            if (juce::String::toHexString (t.uniqueId).equalsIgnoreCase (uid)) return &t;
        return nullptr;
    }
    if (name.isEmpty())
        return nullptr;
    // exact name of the wanted kind, exact name of any kind, then the same two with a substring
    for (int pass = 0; pass < 4; ++pass)
        for (const auto& t : types)
        {
            const bool kindOk = pass % 2 == 1 || t.isInstrument == wantInst;
            const bool nameOk = pass < 2 ? t.name.equalsIgnoreCase (name) : t.name.containsIgnoreCase (name);
            if (kindOk && nameOk) return &t;
        }
    return nullptr;
}

bool MainComponent::resolvePluginSpec (const juce::String& spec, bool wantInst, juce::PluginDescription& out,
                                       juce::String& error)
{
    // "path|Class Name": the part after the last '|' that follows ".vst3" names a class inside the module
    juce::String path = spec, cls;
    const int bar = spec.lastIndexOfChar ('|');
    if (bar > 0 && spec.substring (0, bar).trimEnd().endsWithIgnoreCase (".vst3"))
    {
        path = spec.substring (0, bar).trim();
        cls  = spec.substring (bar + 1).trim();
    }

    if (path.endsWithIgnoreCase (".vst3") || juce::File::isAbsolutePath (path))
    {
        const auto types = typesInFile (juce::File (path).getFullPathName());
        if (types.isEmpty()) { error = "no plugin found in " + path; return false; }
        if (cls.isEmpty() && types.size() == 1) { out = types.getReference (0); return true; }
        if (auto* t = pickType (types, cls, {}, wantInst)) { out = *t; return true; }
        juce::StringArray names;
        for (const auto& t : types) if (names.size() < 30) names.add (t.name);
        if (types.size() > names.size()) names.add ("... (" + juce::String (types.size() - names.size()) + " more: scan_plugin lists them all)");
        error = juce::File (path).getFileName() + " holds " + juce::String (types.size()) + " plug-ins; "
              + (cls.isEmpty() ? juce::String ("add \"|<name>\" to pick one: ") : "none matches \"" + cls + "\": ")
              + names.joinIntoString (", ");
        return false;
    }

    if (auto* t = pickType (knownPlugins.getTypes(), spec, {}, wantInst)) { out = *t; return true; }
    error = "no cached plugin matching \"" + spec + "\"";
    return false;
}

void MainComponent::choosePluginClass (const juce::Array<juce::PluginDescription>& types, bool asInstrument, int track)
{
    // Long shells (hundreds of Waves plug-ins) get one sub-menu per first letter so the menu fits on screen.
    auto menuTypes = std::make_shared<juce::Array<juce::PluginDescription>> (types);
    juce::PopupMenu menu;
    menu.addSectionHeader (juce::File (types.getReference (0).fileOrIdentifier).getFileName()
                           + " - " + juce::String (types.size()) + " plug-ins");
    const auto label = [] (const juce::PluginDescription& d)
    { return (d.isInstrument ? "[inst] " : "[fx] ") + d.name; };

    if (types.size() <= 40)
    {
        for (int i = 0; i < types.size(); ++i)
            menu.addItem (i + 1, label (types.getReference (i)));
    }
    else
    {
        juce::PopupMenu sub;
        juce::juce_wchar letter = 0;
        for (int i = 0; i < types.size(); ++i)
        {
            const auto first = juce::CharacterFunctions::toUpperCase (types.getReference (i).name[0]);
            if (first != letter && sub.getNumItems() > 0)
            {
                menu.addSubMenu (juce::String::charToString (letter), sub);
                sub = juce::PopupMenu();
            }
            letter = first;
            sub.addItem (i + 1, label (types.getReference (i)));
        }
        if (sub.getNumItems() > 0)
            menu.addSubMenu (juce::String::charToString (letter), sub);
    }

    setStatus ("Pick one of the " + juce::String (types.size()) + " plug-ins in this file");
    menu.showMenuAsync (juce::PopupMenu::Options().withTargetComponent (&statusLabel),
        [safe = juce::Component::SafePointer<MainComponent> (this), menuTypes, asInstrument, track] (int result)
        {
            if (safe == nullptr) return;
            if (result <= 0 || result > menuTypes->size()) { safe->setStatus ("No plug-in picked."); return; }
            safe->loadPluginFromDescription (menuTypes->getReference (result - 1), asInstrument, track);
        });
}

void MainComponent::loadPluginFromDescription (const juce::PluginDescription& desc, bool asInstrument, int track)
{
    auto setup = deviceManager.getAudioDeviceSetup();
    const double rate  = setup.sampleRate > 0 ? setup.sampleRate : 48000.0;
    const int    block = setup.bufferSize  > 0 ? setup.bufferSize  : 512;

    setStatus ("Loading " + desc.name + " ...");
    ++pendingLoads;
    formatManager.createPluginInstanceAsync (
        desc, rate, block,
        [this, desc, asInstrument, track, rate, block] (std::unique_ptr<juce::AudioPluginInstance> made, const juce::String& loadError)
        {
            --pendingLoads;
            auto error = loadError;
            auto instance = pluginload::ensureWantedClass (std::move (made), formatManager, desc, rate, block, error);
            if (instance == nullptr)
            {
                setStatus ("Load failed: " + error);
                return;
            }
            if (asInstrument && track >= trkInst2)
                setExtraInstrument (track, std::move (instance), desc);
            else if (asInstrument)
                setInstrumentNode (std::move (instance), desc);
            else if (track >= slotInsertBase)
                setSlotEffect (track, std::move (instance), desc);
            else
                setEffectNode (std::move (instance), desc);
        });
}

static void configureInstance (juce::AudioPluginInstance& instance,
                               const juce::AudioDeviceManager& dm)
{
    instance.enableAllBuses();
    auto setup = dm.getAudioDeviceSetup();
    instance.setPlayConfigDetails (instance.getTotalNumInputChannels(),
                                   instance.getTotalNumOutputChannels(),
                                   setup.sampleRate > 0 ? setup.sampleRate : 48000.0,
                                   setup.bufferSize  > 0 ? setup.bufferSize  : 512);
}

void MainComponent::setEffectNode (std::unique_ptr<juce::AudioPluginInstance> instance,
                                   const juce::PluginDescription& desc)
{
    editorWindow = nullptr;
    if (effectNode != nullptr)
    {
        effectNode->getProcessor()->removeListener (this);
        graph.removeNode (effectNode->nodeID);
    }

    renderEngine.stopRender();
    offlineFx.reset();          // clone of the previous FX, now stale
    currentFxDesc = desc;

    configureInstance (*instance, deviceManager);
    effectNode = graph.addNode (std::move (instance));
    effectNode->setBypassed (preRenderActive() || bypassButton.getToggleState());
    effectNode->getProcessor()->addListener (this);
    currentEffectName = desc.name;

    rebuildConnections();

    if (preRenderActive())
        createOfflineFx();      // re-render kicks off once the clone is ready
    pluginLabel.setText ("FX: " + desc.name + "  ("
                         + juce::String (effectNode->getProcessor()->getTotalNumInputChannels()) + " in / "
                         + juce::String (effectNode->getProcessor()->getTotalNumOutputChannels()) + " out)",
                         juce::dontSendNotification);
    setStatus ("Loaded FX " + desc.name);
}

void MainComponent::setInstrumentNode (std::unique_ptr<juce::AudioPluginInstance> instance,
                                       const juce::PluginDescription& desc)
{
    instEditorWindow = nullptr;
    bounceEngine.stopBounce();
    offlineInst.reset();          // clone of the previous instrument, now stale
    if (instrumentNode != nullptr)
    {
        instrumentNode->getProcessor()->removeListener (this);
        graph.removeNode (instrumentNode->nodeID);
    }

    currentInstDesc = desc;
    configureInstance (*instance, deviceManager);
    instrumentNode = graph.addNode (std::move (instance));
    instrumentNode->getProcessor()->addListener (this);   // knob changes re-bounce the MIDI chain
    instrumentProc = instrumentNode->getProcessor();
    currentInstrumentName = desc.name;

    // Loading an instrument implies wanting to hear it: switch the source stage.
    sourceCombo.setSelectedId (srcInstrument, juce::dontSendNotification);
    applyBackendForMode (srcInstrument);

    rebuildConnections();
    applyModePreset();
    instLabel.setText ("Inst: " + desc.name + "  ("
                       + juce::String (instrumentNode->getProcessor()->getTotalNumOutputChannels()) + " out)",
                       juce::dontSendNotification);
    setStatus ("Loaded instrument " + desc.name + " (source switched to VSTi)");
    if (mpeConfig.enabled)
        sendMpeSetupLive();

    // A different instrument means the bounced wav no longer matches the chain.
    if (midiChainActive())
    {
        instStale = true;
        lastInstChangeMs = juce::Time::getMillisecondCounter();
    }
}

void MainComponent::removeEffect()
{
    editorWindow = nullptr;
    renderEngine.stopRender();
    offlineFx.reset();
    if (effectNode != nullptr)
    {
        effectNode->getProcessor()->removeListener (this);
        graph.removeNode (effectNode->nodeID);
        effectNode = nullptr;
    }
    currentEffectName = {};
    rebuildConnections();
    pluginLabel.setText ("No FX loaded (source -> output monitor)", juce::dontSendNotification);
    setStatus ("FX removed.");

    if (preRenderActive())
        syncOfflineStateAndRender();   // re-render dry
}

void MainComponent::removeInstrument()
{
    instEditorWindow = nullptr;
    bounceEngine.stopBounce();
    offlineInst.reset();
    instrumentProc = nullptr;
    if (instrumentNode != nullptr)
    {
        instrumentNode->getProcessor()->removeListener (this);
        graph.removeNode (instrumentNode->nodeID);
        instrumentNode = nullptr;
    }
    currentInstrumentName = {};
    rebuildConnections();
    applyModePreset();
    instLabel.setText ("No instrument loaded", juce::dontSendNotification);
    setStatus ("Instrument removed.");
}

void MainComponent::saveTracks() const
{
    auto root = new juce::DynamicObject();
    juce::Array<juce::var> list;
    for (int t = 0; t <= numTracks; ++t)          // numTracks = the master
    {
        const TrackStrip* st = t == numTracks ? masterStrip : strips[t];
        auto o = new juce::DynamicObject();
        o->setProperty ("track", t == numTracks ? "master" : t == trkAudio ? "audio" : "inst" + juce::String (t));
        o->setProperty ("gain_db", (double) st->getGainDb());
        o->setProperty ("balance", (double) st->getBalance());
        if (t >= trkInst1 && t < numTracks)
        {
            o->setProperty ("midi_mask", (int) midiFilters[t]->getMask());
            const juce::SpinLock::ScopedLockType sl (midiRouteLock);
            o->setProperty ("midi_input_id", trackMidiInId[t]);
            o->setProperty ("midi_input_name", trackMidiInName[t]);
        }
        if (t < numTracks)
        {
            o->setProperty ("send1_db", (double) sendLevel[t][0]->getGainDb());
            o->setProperty ("send2_db", (double) sendLevel[t][1]->getGainDb());
        }
        list.add (juce::var (o));
    }
    for (int n = 0; n < 2; ++n)                      // the bus return strips
    {
        auto o = new juce::DynamicObject();
        o->setProperty ("track", "send" + juce::String (n + 1));
        o->setProperty ("gain_db", (double) busReturn[n]->getGainDb());
        o->setProperty ("balance", (double) busReturn[n]->getBalance());
        list.add (juce::var (o));
    }
    root->setProperty ("tracks", list);
    tracksFile().replaceWithText (juce::JSON::toString (juce::var (root)));
}

void MainComponent::loadTracks()
{
    const auto f = tracksFile();
    if (! f.existsAsFile())
        return;
    const auto v = juce::JSON::parse (f);
    auto* list = v["tracks"].getArray();
    if (list == nullptr)
        return;
    for (const auto& e : *list)
    {
        const auto name = e["track"].toString();
        if (name == "send1" || name == "send2")
        {
            auto* r = busReturn[name == "send1" ? 0 : 1];
            r->setGainDb ((float) (double) e.getProperty ("gain_db", 0.0));
            r->setBalance ((float) (double) e.getProperty ("balance", 0.0));
            continue;
        }
        const int t = name == "master" ? numTracks : name == "audio" ? trkAudio : name == "inst1" ? trkInst1
                    : name == "inst2" ? trkInst2 : name == "inst3" ? trkInst3 : -1;
        if (t < 0)
            continue;
        if (t < numTracks)
        {
            sendLevel[t][0]->setGainDb ((float) (double) e.getProperty ("send1_db", -100.0));
            sendLevel[t][1]->setGainDb ((float) (double) e.getProperty ("send2_db", -100.0));
        }
        TrackStrip* st = t == numTracks ? masterStrip : strips[t];
        st->setGainDb ((float) (double) e.getProperty ("gain_db", 0.0));
        st->setBalance ((float) (double) e.getProperty ("balance", 0.0));
        if (t >= trkInst1 && t < numTracks && e.hasProperty ("midi_mask"))
            midiFilters[t]->setMask ((juce::uint32) (int) e["midi_mask"]);
        if (t >= trkInst1 && t < numTracks && e["midi_input_id"].toString().isNotEmpty())
        {
            // the identifier first; a device that came back under another identifier is found by its name
            juce::String id = e["midi_input_id"].toString(), inName = e["midi_input_name"].toString();
            for (const auto& d : juce::MidiInput::getAvailableDevices())
                if (d.identifier == id || (d.name == inName && inName.isNotEmpty())) { id = d.identifier; inName = d.name; break; }
            const juce::SpinLock::ScopedLockType sl (midiRouteLock);
            trackMidiInId[t] = id;
            trackMidiInName[t] = inName;
        }
    }
}

void MainComponent::updateSolo()
{
    bool any = false;
    for (int t = 0; t < numTracks; ++t)
        any = any || strips[t]->isSolo();
    for (int t = 0; t < numTracks; ++t)
        strips[t]->setSoloSilenced (any && ! strips[t]->isSolo());
}

void MainComponent::applyModePreset()
{
    const bool anyInst = instrumentNode != nullptr || extra (trkInst2).node != nullptr || extra (trkInst3).node != nullptr;
    const bool instSounds = currentSourceMode() == srcInstrument && anyInst;
    strips[trkAudio]->setModeSilenced (instSounds);
    for (int t = trkInst1; t < numTracks; ++t)
        strips[t]->setModeSilenced (! instSounds);
}

void MainComponent::markBakeDirty()
{
    if (! mixBakeMode)
        return;
    mixBakeDirty = true;
    mixBakeLastChangeMs = juce::Time::getMillisecondCounter();
}

void MainComponent::markMixChanged (int track)
{
    if (mixBakeMode)                                   // the rig re-bakes everything: no engine staleness to track
    {
        markBakeDirty();
        if (track >= trkInst1 && track < numTracks)    // (an instrument track is still baked into the MIDI bounce)
        {
            instStale = true;
            lastInstChangeMs = juce::Time::getMillisecondCounter();
        }
        return;
    }
    const auto now = juce::Time::getMillisecondCounter();
    if (track <= trkAudio || track >= numTracks)       // AUDIO and the master are baked into the pre-render cache
    {
        fxStale = true;
        lastParamChangeMs = now;
    }
    if (track >= trkInst1 && track < numTracks)        // an instrument track is baked into the MIDI bounce
    {
        instStale = true;
        lastInstChangeMs = now;
    }
}

juce::String MainComponent::describeTrack (int index, bool insert) const
{
    if (insert)
        return index >= 0 && index < numTracks ? insertSlot[index].name : juce::String();
    if (index == 0)
        return currentSourceMode() == srcFile ? (filePlayer != nullptr && filePlayer->hasFile() ? "file: " + currentOriginalFile.getFileName() + (cacheInPath() ? " (baked)" : "") : juce::String ("file: (none)"))
                                              : "live in " + juce::String (inputPairStart + 1) + "/" + juce::String (inputPairStart + 2);
    if (index >= MixerPanel::firstBus && index < MixerPanel::masterIndex)
    {
        const auto& name = busSlot[index - MixerPanel::firstBus].name;
        return name.isNotEmpty() ? name : juce::String ("-");
    }
    if (index == MixerPanel::masterIndex)
        return cacheInPath() ? juce::String ("baked into the cache")
                                 : effectNode != nullptr ? "FX: " + currentEffectName : juce::String ("no FX");
    const auto name = index == trkInst1 ? currentInstrumentName : extra (index).name;
    return name.isNotEmpty() ? name : juce::String ("-");
}

int MainComponent::slotFromRole (const juce::String& role)
{
    if (role == "insert_audio") return slotInsertBase + trkAudio;
    if (role == "insert_inst1" || role == "insert_inst") return slotInsertBase + trkInst1;
    if (role == "insert_inst2") return slotInsertBase + trkInst2;
    if (role == "insert_inst3") return slotInsertBase + trkInst3;
    if (role == "send1") return slotBusBase;
    if (role == "send2") return slotBusBase + 1;
    return -1;
}

bool MainComponent::slotsInUse() const
{
    for (auto& s : insertSlot) if (s.node != nullptr) return true;
    for (auto& s : busSlot)    if (s.node != nullptr) return true;
    return false;
}

void MainComponent::setSlotEffect (int slot, std::unique_ptr<juce::AudioPluginInstance> instance, const juce::PluginDescription& desc)
{
    auto& s = fxSlot (slot);
    s.editor = nullptr;
    if (s.node != nullptr)
    {
        s.node->getProcessor()->removeListener (this);
        graph.removeNode (s.node->nodeID);
    }
    configureInstance (*instance, deviceManager);
    s.node = graph.addNode (std::move (instance));
    s.name = desc.name;
    s.node->getProcessor()->addListener (this);          // a knob re-bakes the mix while PRE-RENDER is on
    if (preRenderActive())
    {
        setPreRenderEnabled (false);          // the in-process cache holds the file and the master FX only: decide again who bakes
        setPreRenderEnabled (true);
    }
    rebuildConnections();
    setStatus ("Loaded " + desc.name + (slot >= slotBusBase ? " into SEND " + juce::String (slot - slotBusBase + 1)
                                                            : " as the insert of " + juce::String (slot - slotInsertBase == trkAudio ? "AUDIO" : "INST " + juce::String (slot - slotInsertBase))));
}

void MainComponent::removeSlotEffect (int slot)
{
    auto& s = fxSlot (slot);
    s.editor = nullptr;
    if (s.node != nullptr)
    {
        s.node->getProcessor()->removeListener (this);
        graph.removeNode (s.node->nodeID);
        s.node = nullptr;
    }
    s.name = {};
    if (preRenderActive())
    {
        setPreRenderEnabled (false);
        setPreRenderEnabled (true);
    }
    rebuildConnections();
    setStatus ("Effect slot cleared.");
}

int MainComponent::trackFromRole (const juce::String& role)
{
    if (role == "inst" || role == "instrument" || role == "inst1") return trkInst1;
    if (role == "inst2") return trkInst2;
    if (role == "inst3") return trkInst3;
    return -1;
}

void MainComponent::setExtraInstrument (int track, std::unique_ptr<juce::AudioPluginInstance> instance,
                                        const juce::PluginDescription& desc)
{
    auto& e = extra (track);
    e.editor = nullptr;
    if (e.node != nullptr)
    {
        e.node->getProcessor()->removeListener (this);
        graph.removeNode (e.node->nodeID);
    }

    configureInstance (*instance, deviceManager);
    e.node = graph.addNode (std::move (instance));
    e.name = desc.name;
    e.node->getProcessor()->addListener (this);          // knob changes re-bounce the MIDI chain, like INST 1
    extraProc[track - trkInst2] = e.node->getProcessor();
    rebuildConnections();
    strips[track]->setModeSilenced (false);   // a track loaded next to the others is meant to be heard
    setStatus ("Loaded " + desc.name + " into INST " + juce::String (track)
               + (midiFilters[track]->getMask() == 0 ? " (it gets no MIDI until channels are set: track_set midi_channels)" : ""));
}

void MainComponent::removeExtraInstrument (int track)
{
    auto& e = extra (track);
    e.editor = nullptr;
    extraProc[track - trkInst2] = nullptr;
    if (e.node != nullptr)
    {
        e.node->getProcessor()->removeListener (this);
        graph.removeNode (e.node->nodeID);
        e.node = nullptr;
    }
    e.name = {};
    rebuildConnections();
    applyModePreset();
    setStatus ("INST " + juce::String (track) + " removed.");
}

//==============================================================================
void MainComponent::rebuildConnections()
{
    for (auto c : graph.getConnections())
        graph.removeConnection (c);

    const int mode = currentSourceMode();

    // The same graph the offline rig builds (MixGraph, docs/TRACKS.md): tracks -> master -> out.
    //   track:   source -> [insert] -> strip      (AUDIO: the file player or the live input; INST: the VSTi after its MIDI filter)
    //   sends:   strip -> send level -> send bus n -> [FX] -> return strip -> master      (post-fader, two buses)
    //   master:  [FX insert] -> master strip -> tap -> device out
    MixGraph mix (graph, audioOutNode, Graph::UpdateKind::sync);

    // While the PRE-RENDER cache plays, it already holds the AUDIO strip, the master FX and the master strip: none of them is in the
    // live path (docs/TRACKS.md). It does not hold inserts and sends, so the cache is not used while any is loaded.
    const bool baked = cacheInPath();

    // --- master ---
    std::vector<Graph::Node::Ptr> masterChain;
    if (! baked)
    {
        if (effectNode != nullptr)
        {
            masterChain.push_back (mix.adopt (effectNode, "insert", -1));
            mix.connectMidi (midiInNode, effectNode);          // MIDI-controlled effects
        }
        masterChain.push_back (mix.adopt (masterStripNode, "master", -1));
    }
    masterChain.push_back (mix.adopt (tapNode, "master", -1));
    mix.setMaster (masterChain);

    // --- send buses: the FX slot, then the return strip (a bus with no FX is not built: its sends are not connected) ---
    Graph::Node::Ptr busIn[2];
    for (int n = 0; n < 2; ++n)
        if (busSlot[n].node != nullptr)
            busIn[n] = mix.addBus ({ mix.adopt (busSlot[n].node, "bus", MixGraph::busBase + n),
                                     mix.adopt (busReturnNode[n], "return", MixGraph::busBase + n) });
    auto addSends = [&] (int t)
    {
        for (int n = 0; n < 2; ++n)
            if (busIn[n] != nullptr)
                mix.addSend (stripNode[t], mix.adopt (sendNode[t][n], "send", t), busIn[n], t, n);
    };
    // a track's chain: source, then its insert if one is loaded, then its strip
    auto chainOf = [&] (int t, Graph::Node::Ptr source, const char* role)
    {
        std::vector<Graph::Node::Ptr> chain { mix.adopt (source, role, t) };
        if (insertSlot[t].node != nullptr)
            chain.push_back (mix.adopt (insertSlot[t].node, "insert", t));
        chain.push_back (mix.adopt (stripNode[t], "strip", t));
        return chain;
    };

    // --- AUDIO track: the file player, or the live input (also the fallback when no instrument is loaded) ---
    const bool fileSource = mode == srcFile;
    if (baked)
        mix.addTrack ({ mix.adopt (filePlayerNode, "source", trkAudio) });
    else
    {
        mix.addTrack (chainOf (trkAudio, fileSource ? filePlayerNode : audioInNode, "source"), fileSource ? 0 : inputPairStart);
        addSends (trkAudio);
    }

    // --- INST 1..3: MIDI in -> the track's channel filter -> the VSTi -> [insert] -> strip ---
    for (int t = trkInst1; t < numTracks; ++t)
    {
        const auto inst = t == trkInst1 ? instrumentNode : extra (t).node;
        if (inst == nullptr)
            continue;
        mix.connectMidi (midiInNode, midiFilterNode[t]);
        mix.connectMidi (midiFilterNode[t], inst);
        mix.addTrack (chainOf (t, inst, "inst"));
        addSends (t);
    }

    if (mixerPanel != nullptr)
        mixerPanel->refresh();     // what the strips say follows what is loaded
    soundDiag.event ("graph rebuilt: " + juce::String ((int) graph.getConnections().size()) + " connections, source mode "
                     + juce::String (mode) + (baked ? ", cache in path" : ""));
}

//==============================================================================
void MainComponent::openAudioFileDialog()
{
    juce::File startDir (lastDirFile().loadFileAsString().trim());
    if (! startDir.isDirectory())
        startDir = juce::File::getSpecialLocation (juce::File::userMusicDirectory);

    auto chooser = std::make_shared<juce::FileChooser> (
        "Select an audio file",
        startDir,
        "*.wav;*.aif;*.aiff;*.flac;*.mp3;*.ogg;*.opus;*.m4a;*.aac;*.alac;*.wma;*.caf");

    chooser->launchAsync (juce::FileBrowserComponent::openMode
                          | juce::FileBrowserComponent::canSelectFiles,
        [this, chooser] (const juce::FileChooser& fc)
        {
            auto file = fc.getResult();
            if (file == juce::File{}) return;
            lastDirFile().replaceWithText (file.getParentDirectory().getFullPathName());
            loadAudioFile (file);
        });
}

void MainComponent::loadAudioFile (const juce::File& file)
{
    abandonMidiChain();   // opening a plain audio file replaces the MIDI chain
    ++fileLoads;
    std::unique_ptr<juce::AudioFormatReader> reader (audioFormats.createReaderFor (file));
    if (reader != nullptr)
    {
        finishAudioFileLoad (std::move (reader), file, file);
        return;
    }
    // Not natively decodable (opus / m4a / alac ...) -> ffmpeg fallback.
    setStatus ("No native decoder for " + file.getFileExtension() + " -> converting via ffmpeg ...");
    convertWithFfmpegAsync (file);
}

void MainComponent::convertWithFfmpegAsync (const juce::File& source)
{
    const int load = fileLoads;     // a name per load: the player may still be reading the last one
    const auto dest = work.file (juce::String::formatted ("decode_cache_%04d.wav", load));
    juce::Component::SafePointer<MainComponent> safeThis (this);

    juce::Thread::launch ([safeThis, source, dest, load]
    {
        const auto error = decodeWithFfmpeg (source, dest);

        juce::MessageManager::callAsync ([safeThis, source, dest, error, load]
        {
            if (safeThis == nullptr) return;
            if (load != safeThis->fileLoads) { dest.deleteFile(); return; }     // another file was opened meanwhile
            if (error.isNotEmpty()) { safeThis->setStatus (error); return; }

            std::unique_ptr<juce::AudioFormatReader> reader (
                safeThis->audioFormats.createReaderFor (dest));
            if (reader == nullptr) { safeThis->setStatus ("Could not read converted wav."); return; }
            safeThis->finishAudioFileLoad (std::move (reader), source, dest);
        });
    });
}

void MainComponent::finishAudioFileLoad (std::unique_ptr<juce::AudioFormatReader> reader,
                                         const juce::File& original, const juce::File& readable)
{
    renderEngine.stopRender();   // a running render targets the previous file
    ++fileLoads;
    const juce::File oldPlayable = currentPlayableFile;

    const double srcRate  = reader->sampleRate;
    const int    channels = (int) reader->numChannels;
    fileLengthSamples   = reader->lengthInSamples;
    fileSampleRate      = srcRate;
    currentOriginalFile = original;
    currentPlayableFile = readable;

    if (! filePlayer->loadReader (std::move (reader), loopButton.getToggleState()))
    {
        setStatus ("Failed to load " + original.getFileName());
        return;
    }

    if (oldPlayable != readable && oldPlayable.getFileName().startsWith ("decode_cache_")
        && oldPlayable.getParentDirectory() == work.folder())
        oldPlayable.deleteFile();        // the player let go of it in loadReader

    const double len = filePlayer->transport.getLengthInSeconds();
    posSlider.setRange (0.0, juce::jmax (0.01, len));
    posSlider.setValue (0.0, juce::dontSendNotification);

    fileLabel.setText (original.getFileName()
                       + "  (" + juce::String (srcRate / 1000.0, 1) + " kHz, "
                       + juce::String (channels) + " ch, " + formatTime (len) + ")",
                       juce::dontSendNotification);

    // Opening a file implies wanting to hear it: switch the source stage.
    sourceCombo.setSelectedId (srcFile, juce::dontSendNotification);
    applyBackendForMode (srcFile);
    rebuildConnections();
    applyModePreset();
    setStatus ("Loaded " + original.getFileName() + " (source switched to file player)");

    // The old GPU render belongs to the previous file: play dry until the
    // worker has baked the new one, then hot-swap.
    currentGpuFile = juce::File();
    if (gpuFxButton.getToggleState())
        requestGpuRender();

    if (preRenderButton.getToggleState())
        beginPreRender();   // new file -> new cache
}

juce::String MainComponent::formatTime (double seconds) const
{
    const int total = (int) std::floor (juce::jmax (0.0, seconds));
    return juce::String::formatted ("%d:%02d", total / 60, total % 60);
}

//==============================================================================
// MIDI file -> VSTi offline bounce (Phase C). The bounce result enters the
// normal file-player path, so GPU FX / VST FX / PRE-RENDER apply unchanged.
bool MainComponent::midiChainActive() const
{
    return currentMidiFile != juce::File() && currentOriginalFile == currentMidiFile;
}

void MainComponent::abandonMidiChain()
{
    if (currentMidiFile == juce::File() && ! bounceRunning())
        return;
    bounceEngine.stopBounce();
    currentMidiFile = juce::File();
    firstBouncePending = false;
    instStale = false;
    midiReadyText = "MIDI: none";
    midiStatusLabel.setText ("MIDI: none (bounces thru the VSTi to the file player)",
                             juce::dontSendNotification);
}

void MainComponent::openMidiFileDialog()
{
    if (instrumentNode == nullptr && extra (trkInst2).node == nullptr && extra (trkInst3).node == nullptr)
    {
        setStatus ("Load a VSTi first - the MIDI file is bounced through it.");
        return;
    }

    // Same folder the take recorder saves into: play -> auto-save -> bounce.
    auto chooser = std::make_shared<juce::FileChooser> ("Select a MIDI file", midiFolder,
                                                        "*.mid;*.midi;*.smf");
    chooser->launchAsync (juce::FileBrowserComponent::openMode
                          | juce::FileBrowserComponent::canSelectFiles,
        [this, chooser] (const juce::FileChooser& fc)
        {
            auto file = fc.getResult();
            if (file == juce::File{}) return;
            loadMidiFile (file);
        });
}

void MainComponent::loadMidiFile (const juce::File& file)
{
    juce::FileInputStream in (file);
    juce::MidiFile mf;
    if (! in.openedOk() || ! mf.readFrom (in))
    {
        setStatus ("Could not read MIDI file " + file.getFileName());
        return;
    }
    mf.convertTimestampTicksToSeconds();   // applies the tempo map

    juce::MidiMessageSequence merged;
    for (int t = 0; t < mf.getNumTracks(); ++t)
        merged.addSequence (*mf.getTrack (t), 0.0);
    merged.sort();

    if (merged.getNumEvents() == 0)
    {
        setStatus ("No events in " + file.getFileName());
        return;
    }

    // MPE: keep every channel as written, make sure the zone is configured
    // before the first note, and deliver a note's expression ahead of its note-on.
    merged = prepareMidiForInstrument (std::move (merged), mpeNote);

    bounceEngine.stopBounce();
    midiSequence       = std::move (merged);
    currentMidiFile    = file;
    firstBouncePending = true;
    instStale          = false;
    midiReadyText = "MIDI: " + file.getFileName() + (mpeNote.isNotEmpty() ? "  [" + mpeNote + "]" : juce::String());
    midiStatusLabel.setText ("MIDI: bouncing " + file.getFileName() + " thru "
                             + currentInstrumentName + " ...", juce::dontSendNotification);
    syncInstStateAndBounce();
}

void MainComponent::createOfflineInstAndBounce()
{
    offlineInstLoading = true;
    setStatus ("Creating offline VSTi instance ...");
    auto setup = deviceManager.getAudioDeviceSetup();
    formatManager.createPluginInstanceAsync (
        currentInstDesc,
        setup.sampleRate > 0 ? setup.sampleRate : 48000.0, 4096,
        [this, desc = currentInstDesc, rate = setup.sampleRate > 0 ? setup.sampleRate : 48000.0]
        (std::unique_ptr<juce::AudioPluginInstance> made, const juce::String& loadError)
        {
            auto error = loadError;
            auto instance = pluginload::ensureWantedClass (std::move (made), formatManager, desc, rate, 4096, error);
            offlineInstLoading = false;
            if (instance == nullptr)
            {
                firstBouncePending = false;
                midiStatusLabel.setText ("MIDI: offline VSTi load failed", juce::dontSendNotification);
                setStatus ("Offline VSTi load failed: " + error);
                return;
            }
            instance->enableAllBuses();
            offlineInst = std::move (instance);
            if (currentMidiFile != juce::File())
                syncInstStateAndBounce();
        });
}

void MainComponent::syncInstStateAndBounce()
{
    const bool anyInst = instrumentNode != nullptr || extra (trkInst2).node != nullptr || extra (trkInst3).node != nullptr;
    if (! anyInst || currentMidiFile == juce::File() || bounceRunning())
        return;
    if (instrumentsNeedRig())
    {
        startMidiMixBounce();       // INST 2 / 3 or a channel mask: the rig renders the instrument tracks together
        return;
    }
    if (instrumentNode == nullptr)
        return;
    if (offlineInst == nullptr)
    {
        if (! offlineInstLoading)
            createOfflineInstAndBounce();   // bounce starts when the clone arrives
        return;
    }

    juce::MemoryBlock state;
    instrumentNode->getProcessor()->getStateInformation (state);
    if (state.getSize() > 0)
        offlineInst->setStateInformation (state.getData(), (int) state.getSize());

    // Same JUCE-VST3 wrapper trap as the offline FX clone: a bypass PARAMETER
    // may have travelled inside the state copy. Clear it explicitly.
    if (auto* bypass = offlineInst->getBypassParameter())
        bypass->setValueNotifyingHost (0.0f);

    auto setup = deviceManager.getAudioDeviceSetup();
    ++bounceGeneration;
    const auto out = work.file (juce::String::formatted ("midi_bounce_%04d.wav", bounceGeneration));
    bounceEngine.startBounce (midiSequence, offlineInst.get(),
                              setup.sampleRate > 0 ? setup.sampleRate : 48000.0, out);
}

void MainComponent::handleBounceDone (bool ok, juce::File out, juce::String info)
{
    if (currentMidiFile == juce::File())   // chain abandoned while the bounce ran
    {
        out.deleteFile();
        return;
    }
    if (! ok)
    {
        out.deleteFile();
        firstBouncePending = false;
        midiReadyText = "MIDI bounce failed: " + info;
        midiStatusLabel.setText (midiReadyText, juce::dontSendNotification);
        setStatus ("MIDI bounce failed: " + info);
        return;
    }

    midiReadyText = "MIDI: " + currentMidiFile.getFileName() + " - bounce ready (" + info + ")"
                    + (mpeNote.isNotEmpty() ? "  [" + mpeNote + "]" : juce::String());
    auto isBounceFile = [] (const juce::File& f) { return f.getFileName().startsWith ("midi_bounce_"); };

    if (firstBouncePending)
    {
        firstBouncePending = false;
        std::unique_ptr<juce::AudioFormatReader> reader (audioFormats.createReaderFor (out));
        if (reader == nullptr)
        {
            midiStatusLabel.setText ("MIDI: could not read bounced wav", juce::dontSendNotification);
            return;
        }
        const juce::File oldWav = currentPlayableFile;
        // original = the .mid file: the file label names it and midiChainActive() keys on it.
        finishAudioFileLoad (std::move (reader), currentMidiFile, out);
        if (oldWav != out && isBounceFile (oldWav))
            oldWav.deleteFile();
        midiStatusLabel.setText (midiReadyText, juce::dontSendNotification);
        return;
    }

    // Knob re-bounce: hot-swap at the playback position (GPU FX flow's sibling).
    std::unique_ptr<juce::AudioFormatReader> probe (audioFormats.createReaderFor (out));
    if (probe == nullptr)
    {
        midiStatusLabel.setText ("MIDI: could not read bounced wav", juce::dontSendNotification);
        return;
    }
    const juce::int64 newLen  = probe->lengthInSamples;
    const double      newRate = probe->sampleRate;
    probe.reset();

    const juce::File oldWav     = currentPlayableFile;
    const bool       lenChanged = newLen != fileLengthSamples;
    currentPlayableFile = out;
    fileLengthSamples   = newLen;
    fileSampleRate      = newRate;

    if (gpuFxButton.getToggleState())
    {
        // The audible file is the GPU generation: keep playing it and re-render
        // from the new bounce; handleGpuRenderDone hot-swaps when it lands.
        requestGpuRender();
    }
    else
    {
        swapPlayableFilePreservingPosition (out);
        posSlider.setRange (0.0, juce::jmax (0.01, filePlayer->transport.getLengthInSeconds()));
        if (preRenderActive())
        {
            if (lenChanged)
                beginPreRender();              // cache must be re-sized
            else
                syncOfflineStateAndRender();   // re-lay cursor-first from the new bounce
        }
    }

    if (oldWav != out && isBounceFile (oldWav))
        oldWav.deleteFile();   // may fail while a stale GPU render still reads it - harmless
    midiStatusLabel.setText (midiReadyText, juce::dontSendNotification);
}

//==============================================================================
bool MainComponent::preRenderActive() const
{
    return preRenderButton.getToggleState() && currentSourceMode() == srcFile;
}

void MainComponent::setPreRenderEnabled (bool shouldEnable)
{
    if (shouldEnable)
    {
        if (currentSourceMode() != srcFile || ! filePlayer->hasFile())
        {
            setStatus ("PRE-RENDER needs the file player as source with a file loaded.");
            preRenderButton.setToggleState (false, juce::dontSendNotification);
            return;
        }
        preRenderButton.setToggleState (true, juce::dontSendNotification);
        // with inserts or send buses loaded the in-process engine (file + master FX) cannot hold the mix: the rig bakes all of it
        mixBakeMode = slotsInUse();
        mixBakeReady = false;
        mixBakeDirty = false;
        if (mixBakeMode)
        {
            renderLabel.setText ("PRE-RENDER: baking the mix (rig) ...", juce::dontSendNotification);
            setStatus ("PRE-RENDER: inserts / send buses are loaded, so the rig bakes the whole mix (changes re-bake it when things are quiet).");
            startMixBake();
            return;
        }
        beginPreRender();
    }
    else
    {
        preRenderButton.setToggleState (false, juce::dontSendNotification);
        renderEngine.stopRender();
        mixBakeMode = false;
        mixBakeReady = false;
        mixBakeDirty = false;
        filePlayer->reattachReader();
        if (effectNode != nullptr)
            effectNode->setBypassed (bypassButton.getToggleState());
        rebuildConnections();
        renderLabel.setText ("PRE-RENDER off", juce::dontSendNotification);
        setStatus ("PRE-RENDER off: FX back in the live path.");
    }
}

void MainComponent::beginPreRender()
{
    if (mixBakeMode)
    {
        startMixBake();       // a new file, a new bounce: bake again
        return;
    }
    renderEngine.stopRender();

    // 150M samples @48k stereo float ~= 52 min / 1.2 GB RAM - a sane ceiling.
    if (fileLengthSamples <= 0 || fileLengthSamples > 150'000'000)
    {
        setStatus ("File too long for PRE-RENDER cache (or no file).");
        preRenderButton.setToggleState (false, juce::dontSendNotification);
        return;
    }

    // Safe to (re)allocate here: the transport is currently on the reader
    // source (fresh load or toggle-on), so nothing reads the cache buffer.
    renderCache.primed.store (false);   // toggle-on always starts with a deterministic full render
    renderCache.valid.store (0);
    renderCache.length     = fileLengthSamples;
    renderCache.sampleRate = fileSampleRate;
    renderCache.data.setSize (2, (int) fileLengthSamples, false, true, true);

    if (cacheSource == nullptr)
        cacheSource = std::make_unique<CacheAudioSource> (renderCache);
    cacheSource->setLooping (loopButton.getToggleState());

    filePlayer->attachExternalSource (cacheSource.get(), fileSampleRate);
    if (effectNode != nullptr)
        effectNode->setBypassed (true);   // live node parked; render thread owns the sound
    rebuildConnections();

    if (effectNode != nullptr && offlineFx == nullptr)
    {
        if (! offlineFxLoading)
            createOfflineFx();            // render starts when the clone arrives
    }
    else
        syncOfflineStateAndRender();
}

void MainComponent::createOfflineFx()
{
    if (mixBakeMode)
    {
        markBakeDirty();      // the rig makes its own instances
        return;
    }
    offlineFxLoading = true;
    setStatus ("Creating offline FX instance ...");
    formatManager.createPluginInstanceAsync (
        currentFxDesc,
        fileSampleRate > 0 ? fileSampleRate : 48000.0, 4096,
        [this, desc = currentFxDesc, rate = fileSampleRate > 0 ? fileSampleRate : 48000.0]
        (std::unique_ptr<juce::AudioPluginInstance> made, const juce::String& loadError)
        {
            auto error = loadError;
            auto instance = pluginload::ensureWantedClass (std::move (made), formatManager, desc, rate, 4096, error);
            offlineFxLoading = false;
            if (instance == nullptr)
            {
                setStatus ("Offline FX load failed: " + error);
                setPreRenderEnabled (false);
                return;
            }
            offlineFx = std::move (instance);
            if (preRenderActive())
                syncOfflineStateAndRender();
        });
}

void MainComponent::syncOfflineStateAndRender (bool quickOnly)
{
    if (mixBakeMode)
    {
        markBakeDirty();      // no cursor-first quick updates in the rig: one bake, once things are quiet
        return;
    }
    if (effectNode != nullptr && offlineFx != nullptr)
    {
        juce::MemoryBlock state;
        effectNode->getProcessor()->getStateInformation (state);
        if (state.getSize() > 0)
            offlineFx->setStateInformation (state.getData(), (int) state.getSize());

        // Node::setBypassed(true) on the parked live node maps to a real
        // bypass PARAMETER for JUCE-built VST3s (the wrapper auto-adds one),
        // and that just travelled into the clone via the state copy - so the
        // clone would render a bit-perfect dry pass. Clear it explicitly.
        // (Most commercial plugins expose no bypass parameter, which is why
        // they were unaffected.)
        if (auto* bypass = offlineFx->getBypassParameter())
            bypass->setValueNotifyingHost (0.0f);
    }

    fxStale = false;

    // After the first full render, re-renders target a SWITCH POINT slightly
    // ahead of the playhead (HLS-style segment switch): by the time playback
    // arrives there, the new sound is already laid down - a deterministic,
    // sample-aligned transition instead of a writer-overtakes-reader race.
    // Quick renders only refresh a short window past the switch point; the
    // deferred full render (janitor) sweeps the file once the knobs go quiet.
    juce::int64 startSample = 0, quickWindow = 0;
    if (renderCache.primed.load())
    {
        const double curSec = filePlayer->transport.getCurrentPosition();
        double leadSec = 0.0;
        if (filePlayer->transport.isPlaying())
        {
            // Enough lead to burn the 2s warm-up before the playhead arrives,
            // scaled by the measured render speed (0.5s fast .. 3s heavy).
            leadSec = juce::jlimit (0.5, 3.0, 1.5 * 2.0 / juce::jmax (1.0f, lastRenderSpeed));
        }
        startSample = (juce::int64) ((curSec + leadSec) * fileSampleRate);
        if (startSample >= fileLengthSamples)
            startSample = loopButton.getToggleState() ? startSample - fileLengthSamples
                                                      : fileLengthSamples;
        if (quickOnly)
            quickWindow = (juce::int64) (25.0 * fileSampleRate);
    }

    renderEngine.stopRender();      // the gains below are read by the render thread
    {
        // the cache is the whole mix path: AUDIO strip -> FX -> master strip (both are bypassed live while it plays)
        float al, ar, ml, mr;
        TrackStrip::gains (strips[trkAudio]->getGainDb(), strips[trkAudio]->getBalance(), ! strips[trkAudio]->isSounding(), al, ar);
        TrackStrip::gains (masterStrip->getGainDb(), masterStrip->getBalance(), masterStrip->isMuted(), ml, mr);
        renderEngine.setStripGains (al, ar, ml, mr);
    }
    renderEngine.startRender (effectivePlayableFile(), audioFormats,
                              effectNode != nullptr ? offlineFx.get() : nullptr,
                              renderCache, startSample, quickWindow);
}

//==============================================================================
juce::File MainComponent::effectivePlayableFile() const
{
    // What the pre-render engine (and, via swap, the file player) should read:
    // the GPU-baked generation file when GPU FX is active, else the plain file.
    if (gpuFxButton.getToggleState() && currentGpuFile.existsAsFile())
        return currentGpuFile;
    return currentPlayableFile;
}

bool MainComponent::swapPlayableFilePreservingPosition (const juce::File& f)
{
    std::unique_ptr<juce::AudioFormatReader> reader (audioFormats.createReaderFor (f));
    if (reader == nullptr)
    {
        setStatus ("Could not read " + f.getFileName());
        return false;
    }

    auto& t = filePlayer->transport;
    const bool   usingExternal = filePlayer->isUsingExternalSource();
    const double pos           = t.getCurrentPosition();
    const bool   playing       = t.isPlaying();

    if (! filePlayer->loadReader (std::move (reader), loopButton.getToggleState()))
        return false;

    // In PRE-RENDER mode the audible sound comes from the cache: put the
    // transport back on it, the fresh reader waits for pre-render-off.
    if (usingExternal && cacheSource != nullptr)
        filePlayer->attachExternalSource (cacheSource.get(), fileSampleRate);

    t.setPosition (pos);
    if (playing)
        t.start();
    return true;
}

void MainComponent::setGpuFxEnabled (bool shouldEnable)
{
    if (shouldEnable)
    {
        if (currentSourceMode() != srcFile || ! filePlayer->hasFile())
        {
            setStatus ("GPU FX needs the file player as source with a file loaded.");
            gpuFxButton.setToggleState (false, juce::dontSendNotification);
            return;
        }
        gpuFxButton.setToggleState (true, juce::dontSendNotification);
        gpuWorker.start();
        requestGpuRender();
    }
    else
    {
        gpuFxButton.setToggleState (false, juce::dontSendNotification);
        const juce::File old = currentGpuFile;
        currentGpuFile = juce::File();
        gpuDirty = false;

        if (filePlayer->hasFile() && old != juce::File())
            swapPlayableFilePreservingPosition (currentPlayableFile);
        old.deleteFile();

        if (preRenderActive())
            syncOfflineStateAndRender();   // cache back to the dry source
        gpuStatusLabel.setText ("GPU FX off", juce::dontSendNotification);
        setStatus ("GPU FX off: playing the plain file.");
    }
}

void MainComponent::requestGpuRender()
{
    if (! filePlayer->hasFile() || currentPlayableFile == juce::File())
        return;
    gpuWorker.start();
    ++gpuGeneration;
    const auto out = work.file (juce::String::formatted ("gpu_cache_%04d.wav", gpuGeneration));
    gpuWorker.requestRender (currentPlayableFile, out, collectGpuParams());
    gpuStatusLabel.setText ("GPU: rendering...", juce::dontSendNotification);
}

void MainComponent::handleGpuRenderDone (bool ok, juce::String info, juce::File in, juce::File out)
{
    if (! gpuFxButton.getToggleState())      // disabled while the render ran
    {
        out.deleteFile();
        return;
    }
    if (! ok)
    {
        gpuReadyText = "GPU render failed: " + info;
        gpuStatusLabel.setText (gpuReadyText, juce::dontSendNotification);
        return;
    }
    if (in != currentPlayableFile)           // a different file was loaded meanwhile
    {
        out.deleteFile();
        requestGpuRender();
        return;
    }

    const juce::File old = currentGpuFile;
    if (swapPlayableFilePreservingPosition (out))
    {
        currentGpuFile = out;
        if (old != juce::File() && old != out)
            old.deleteFile();                // reader released it in the swap

        gpuReadyText = "GPU ready (" + info + ")";
        gpuStatusLabel.setText (gpuReadyText, juce::dontSendNotification);

        // The cache holds the previous sound; re-lay it cursor-first so the
        // new render fades in at the switch point (existing mechanism).
        if (preRenderActive())
            syncOfflineStateAndRender();
    }
    else
    {
        out.deleteFile();
        gpuReadyText = "GPU: could not open rendered file";
        gpuStatusLabel.setText (gpuReadyText, juce::dontSendNotification);
    }
}

void MainComponent::buildGpuPanel (const juce::var& describeResponse)
{
    gpuModules.clear();

    const auto modules = describeResponse["modules"];
    if (! modules.isArray() || modules.size() == 0)
        return;

    auto markDirty = [this]
    {
        gpuDirty = true;
        lastGpuChangeMs = juce::Time::getMillisecondCounter();
    };

    for (const auto& m : *modules.getArray())
    {
        GpuModule gm;
        gm.name = m["name"].toString();

        gm.enable = std::make_unique<juce::ToggleButton> ("[" + m["label"].toString() + "]");
        gm.enable->setToggleState ((bool) m.getProperty ("default_enabled", true),
                                   juce::dontSendNotification);
        gm.enable->setColour (juce::ToggleButton::textColourId, juce::Colours::mediumpurple);
        gm.enable->onClick = markDirty;
        gpuPanelHolder.addAndMakeVisible (*gm.enable);

        const auto params = m["params"];
        if (params.isArray())
        {
            for (const auto& p : *params.getArray())
            {
                GpuControl c;
                c.name = p["name"].toString();
                c.type = p["type"].toString();
                const auto label = p["label"].toString();

                if (c.type == "bool")
                {
                    c.toggle = std::make_unique<juce::ToggleButton> (label);
                    c.toggle->setToggleState ((bool) p["default"], juce::dontSendNotification);
                    c.toggle->onClick = markDirty;
                    gpuPanelHolder.addAndMakeVisible (*c.toggle);
                }
                else if (c.type == "choice")
                {
                    c.label = std::make_unique<juce::Label> (juce::String(), label);
                    c.label->setFont (juce::FontOptions (12.0f));
                    c.label->setColour (juce::Label::textColourId, juce::Colours::lightgrey);
                    gpuPanelHolder.addAndMakeVisible (*c.label);

                    c.combo = std::make_unique<juce::ComboBox>();
                    const auto options = p["options"];
                    if (options.isArray())
                        for (int i = 0; i < options.size(); ++i)
                            c.combo->addItem (options[i].toString(), i + 1);
                    const auto def = p["default"].toString();
                    for (int i = 1; i <= c.combo->getNumItems(); ++i)
                        if (c.combo->getItemText (i - 1) == def)
                            { c.combo->setSelectedId (i, juce::dontSendNotification); break; }
                    if (c.combo->getSelectedId() == 0 && c.combo->getNumItems() > 0)
                        c.combo->setSelectedId (1, juce::dontSendNotification);
                    c.combo->onChange = markDirty;
                    gpuPanelHolder.addAndMakeVisible (*c.combo);
                }
                else   // float / int
                {
                    c.label = std::make_unique<juce::Label> (juce::String(), label);
                    c.label->setFont (juce::FontOptions (12.0f));
                    c.label->setColour (juce::Label::textColourId, juce::Colours::lightgrey);
                    gpuPanelHolder.addAndMakeVisible (*c.label);

                    c.slider = std::make_unique<juce::Slider> (juce::Slider::LinearHorizontal,
                                                               juce::Slider::TextBoxRight);
                    c.slider->setTextBoxStyle (juce::Slider::TextBoxRight, false, 52, 18);
                    c.slider->setRange ((double) p.getProperty ("min", 0.0),
                                        (double) p.getProperty ("max", 1.0),
                                        (double) p.getProperty ("step", 0.0));
                    c.slider->setValue ((double) p["default"], juce::dontSendNotification);
                    c.slider->onValueChange = markDirty;
                    gpuPanelHolder.addAndMakeVisible (*c.slider);
                }
                gm.controls.push_back (std::move (c));
            }
        }
        gpuModules.push_back (std::move (gm));
    }

    // The panel lives in a viewport capped at 340 px: five modules of chain
    // outgrow any window, so the chain scrolls instead of the app growing.
    setSize (960, mixerHeight + juce::jmax (846, 690 + juce::jmin (340, gpuPanelContentHeight())));
}

int MainComponent::gpuPanelContentHeight() const
{
    int h = 0;
    for (const auto& gm : gpuModules)
        h += 28 + ((int) gm.controls.size() + 1) / 2 * 26 + 6;
    return h;
}

juce::var MainComponent::collectGpuParams() const
{
    // Module chain for the worker: enabled modules in describe order.
    juce::Array<juce::var> chain;
    for (const auto& gm : gpuModules)
    {
        if (gm.enable == nullptr || ! gm.enable->getToggleState())
            continue;
        auto* params = new juce::DynamicObject();
        for (const auto& c : gm.controls)
            params->setProperty (c.name,
                c.type == "bool"   ? juce::var (c.toggle->getToggleState())
              : c.type == "choice" ? juce::var (c.combo->getText())
                                   : juce::var (c.slider->getValue()));
        auto* entry = new juce::DynamicObject();
        entry->setProperty ("module", gm.name);
        entry->setProperty ("params", juce::var (params));
        chain.add (juce::var (entry));
    }
    return juce::var (chain);
}

//==============================================================================
void MainComponent::audioProcessorParameterChanged (juce::AudioProcessor* proc, int, float)
{
    // May arrive on any thread: only touch atomics.
    if (mixBakeMode)
        markBakeDirty();          // any knob of anything in the mix: the rig re-bakes it
    if (mixBakeMode && proc != nullptr && ! (proc == instrumentProc.load() || proc == extraProc[0].load() || proc == extraProc[1].load()))
        return;                   // (not an instrument: nothing else to mark; the engine's fxStale is not used while the rig bakes)
    if (proc != nullptr && (proc == instrumentProc.load() || proc == extraProc[0].load() || proc == extraProc[1].load()))
    {
        instStale = true;
        lastInstChangeMs = juce::Time::getMillisecondCounter();
    }
    else
    {
        fxStale = true;
        lastParamChangeMs = juce::Time::getMillisecondCounter();
    }
}

void MainComponent::audioProcessorChanged (juce::AudioProcessor* proc, const ChangeDetails& details)
{
    if (details.parameterInfoChanged || details.programChanged)
    {
        if (mixBakeMode)
            markBakeDirty();
        if (mixBakeMode && proc != nullptr && ! (proc == instrumentProc.load() || proc == extraProc[0].load() || proc == extraProc[1].load()))
            return;
        if (proc != nullptr && (proc == instrumentProc.load() || proc == extraProc[0].load() || proc == extraProc[1].load()))
        {
            instStale = true;
            lastInstChangeMs = juce::Time::getMillisecondCounter();
        }
        else
        {
            fxStale = true;
            lastParamChangeMs = juce::Time::getMillisecondCounter();
        }
    }
}

//==============================================================================
void MainComponent::toggleEditorFor (Graph::Node::Ptr node, const juce::String& name,
                                     std::unique_ptr<juce::DocumentWindow>& window)
{
    if (window != nullptr) { window = nullptr; return; }
    if (node == nullptr)   { setStatus ("No plugin to show."); return; }

    auto* proc = node->getProcessor();
    juce::AudioProcessorEditor* editor = proc->hasEditor() ? proc->createEditorAndMakeActive()
                                                           : new juce::GenericAudioProcessorEditor (*proc);
    if (editor == nullptr) editor = new juce::GenericAudioProcessorEditor (*proc);
    window.reset (new PluginEditorWindow (name, editor));
}

//==============================================================================
// MPE
juce::String MainComponent::describeMidiSequence (const juce::MidiMessageSequence& seq) const
{
    const auto chans = mpe::noteChannels (seq);
    juce::String s;
    if (mpe::hasZoneSetup (seq))
        s = "MPE zone setup in file, ";
    else if (chans.size() >= 2)
        s = "no MPE zone setup, ";
    s += juce::String ((int) chans.size()) + " note channel" + (chans.size() == 1 ? "" : "s");
    return s;
}

void MainComponent::injectMidi (const juce::MidiMessage& m)
{
    auto msg = m;
    msg.setTimeStamp (juce::Time::getMillisecondCounterHiRes() * 0.001);
    routeMidi (msg, nullptr);   // every INST track (by channel) and the master FX
    midiRecorder.handleMessage (msg);
    if (midiThru.load())
    {
        const juce::ScopedLock sl (midiOutLock);
        if (midiOut != nullptr)
            midiOut->sendMessageNow (msg);
    }
}

juce::MidiMessageSequence MainComponent::prepareMidiForInstrument (juce::MidiMessageSequence seq, juce::String& note) const
{
    note = describeMidiSequence (seq);
    bool needSetup = mpeConfig.enabled;
    // MPE on + one note channel + pitch bend + no zone setup: the bend was written for one
    // channel, so it can only mean "the top note". Give every note its own channel.
    if (mpeConfig.enabled && mpe::noteChannels (seq).size() == 1 && mpe::hasPitchBend (seq)
        && ! mpe::hasZoneSetup (seq))
    {
        auto r = mpe::topBendSplit (seq, mpeConfig);
        seq = std::move (r.seq);
        note += " -> bend on the top note only: " + juce::String (r.notes) + " notes split, "
                + juce::String (r.bends) + " bends routed"
                + (r.steals > 0 ? ", " + juce::String (r.steals) + " stolen" : juce::String());
    }
    if (needSetup && ! mpe::hasZoneSetup (seq))
    {
        mpe::prependZoneSetup (seq, mpeConfig);
        note += " (zone setup added)";
    }
    mpe::noteOnsLast (seq);
    return seq;
}

void MainComponent::sendMpeSetupLive()
{
    for (const auto& m : mpe::zoneSetup (mpeConfig))
        injectMidi (m);
}

void MainComponent::setMpeEnabled (bool on, bool rebounce)
{
    mpeConfig.enabled = on;
    mpeButton.setToggleState (on, juce::dontSendNotification);
    mpeFile().replaceWithText (on ? "1" : "0");
    if (on)
        sendMpeSetupLive();
    setStatus (on ? "MPE on: lower-zone setup sent (" + juce::String (mpeConfig.members) + " members, +/-"
                        + juce::String (mpeConfig.memberPB) + " st)"
                  : "MPE off (channels still pass through untouched)");
    if (rebounce && currentMidiFile != juce::File() && midiSequence.getNumEvents() > 0 && ! bounceRunning())
        loadMidiFile (currentMidiFile);   // re-bounce with / without the added setup
}

//==============================================================================
void MainComponent::handleIncomingMidiMessage (juce::MidiInput* source, const juce::MidiMessage& m)
{
    routeMidi (m, source);
    midiRecorder.handleMessage (m);   // dashcam capture, independent of the thru switch

    if (! midiThru.load()) return;
    const juce::ScopedLock sl (midiOutLock);
    if (midiOut != nullptr)
        midiOut->sendMessageNow (m);
}

void MainComponent::changeListenerCallback (juce::ChangeBroadcaster*)
{
    // Device layout may have changed; keep monitor/plugin wiring valid.
    rebuildConnections();
}

void MainComponent::timerCallback()
{
    tickSoundDiag();

    // --- PRE-RENDER housekeeping ---
    if (mixBakeMode && preRenderActive())
    {
        const auto now = juce::Time::getMillisecondCounter();
        if (mixBakeDirty.load() && ! mixBakeRunning && ! rigWorker.isRunning() && now - mixBakeLastChangeMs.load() > 800)
            startMixBake();
        if (mixBakeRunning)
            renderLabel.setText (mixBakeReady ? "PRE-RENDER: re-baking the mix (rig) ..." : "PRE-RENDER: baking the mix (rig) ...", juce::dontSendNotification);
        else if (mixBakeDirty.load())
            renderLabel.setText ("PRE-RENDER: the mix changed - re-bake pending ...", juce::dontSendNotification);
    }
    else if (preRenderActive())
    {
        if (renderEngine.isRendering())
        {
            lastRenderSpeed = renderEngine.speedX.load();
            const char* fmt = renderEngine.quickMode.load()  ? "Quick update... %d%%  (%.1fx realtime)"
                            : renderEngine.fromCursor.load() ? "Updating from cursor... %d%%  (%.1fx realtime)"
                                                             : "Rendering... %d%%  (%.1fx realtime)";
            renderLabel.setText (juce::String::formatted (fmt,
                                     (int) (renderEngine.progress.load() * 100.0f),
                                     lastRenderSpeed),
                                 juce::dontSendNotification);
        }
        else if (renderEngine.failed.load())
            renderLabel.setText ("Render FAILED", juce::dontSendNotification);
        else if (fxStale.load())
            renderLabel.setText ("FX changed - re-render pending...", juce::dontSendNotification);
        else if (needsFullRefresh)
            renderLabel.setText ("Window fresh - full sweep when knobs settle...", juce::dontSendNotification);
        else if (renderEngine.finished.load())
            renderLabel.setText (juce::String::formatted ("Cache ready  (%.1fx realtime)",
                                                          lastRenderSpeed),
                                 juce::dontSendNotification);

        const auto now = juce::Time::getMillisecondCounter();
        const bool renderIdle = ! renderEngine.isRendering() && ! offlineFxLoading;

        // Debounced quick render after knob movement: only refresh the
        // listening window, so knob-twiddling stays cheap.
        if (fxStale.load() && renderIdle && now - lastParamChangeMs.load() > 600)
        {
            syncOfflineStateAndRender (true);
            needsFullRefresh = true;
        }
        // Janitor: once the knobs have been quiet for a while, do the full
        // cursor-first sweep so the whole cache converges to fresh.
        else if (needsFullRefresh && renderIdle && ! fxStale.load()
                 && now - lastParamChangeMs.load() > 3000)
        {
            needsFullRefresh = false;
            syncOfflineStateAndRender (false);
        }
    }

    // --- GPU FX housekeeping ---
    if (gpuFxButton.getToggleState())
    {
        const auto workerText = gpuWorker.getStatusText();   // empty when ready
        if (workerText.isNotEmpty())
            gpuStatusLabel.setText (workerText, juce::dontSendNotification);
        else if (! gpuDirty.load())
            gpuStatusLabel.setText (gpuReadyText, juce::dontSendNotification);
        else
            gpuStatusLabel.setText ("GPU: knobs changed - re-render pending...", juce::dontSendNotification);

        // Same debounce idea as the FX-knob path: re-render once the GPU
        // knobs have been quiet for 600 ms and the worker is idle.
        const auto now = juce::Time::getMillisecondCounter();
        if (gpuDirty.load() && gpuWorker.isIdleReady()
            && now - lastGpuChangeMs.load() > 600)
        {
            gpuDirty = false;
            requestGpuRender();
        }
    }

    // --- MIDI take recorder housekeeping ---
    {
        const auto saved = midiRecorder.poll();
        if (saved != juce::File())
            setStatus ("MIDI take saved: " + saved.getFileName());

        const auto recText = midiRecorder.isTakeOpen()
            ? juce::String::formatted ("REC * %d", midiRecorder.getNoteCount())
            : juce::String ("MIDI REC");
        if (midiRecButton.getButtonText() != recText)
            midiRecButton.setButtonText (recText);
    }

    // --- MIDI bounce housekeeping ---
    if (bounceEngine.isBouncing())
    {
        midiStatusLabel.setText (juce::String::formatted ("MIDI: bouncing... %d%%  (%.1fx realtime)",
                                     (int) (bounceEngine.progress.load() * 100.0f),
                                     bounceEngine.speedX.load()),
                                 juce::dontSendNotification);
    }
    else if (multiBounceRunning)
    {
        // the rig reports no progress: the label set when it started stays
    }
    else if (midiChainActive())
    {
        if (instStale.load())
            midiStatusLabel.setText ("MIDI: VSTi changed - re-bounce pending...",
                                     juce::dontSendNotification);

        // Same debounce as the FX/GPU knobs: re-bounce once the VSTi has been
        // quiet for 600 ms, then hot-swap at the playback position.
        const auto now = juce::Time::getMillisecondCounter();
        const bool anyInstLoaded = instrumentNode != nullptr || extra (trkInst2).node != nullptr || extra (trkInst3).node != nullptr;
        if (instStale.load() && ! offlineInstLoading && anyInstLoaded
            && now - lastInstChangeMs.load() > 600)
        {
            instStale = false;
            syncInstStateAndBounce();
        }
    }

    if (! filePlayer->hasFile())
        return;

    auto& t = filePlayer->transport;
    const double pos = t.getCurrentPosition();
    const double len = t.getLengthInSeconds();

    if (! posSlider.isMouseButtonDown())
        posSlider.setValue (pos, juce::dontSendNotification);

    timeLabel.setText (formatTime (pos) + " / " + formatTime (len), juce::dontSendNotification);
    playButton.setButtonText (t.isPlaying() ? "Pause" : "Play");
}

//==============================================================================
void MainComponent::drawStageBox (juce::Graphics& g, juce::Rectangle<int> b,
                                  const juce::String& title, juce::Colour accent) const
{
    if (b.isEmpty()) return;
    g.setColour (juce::Colour (0xff262b34));
    g.fillRoundedRectangle (b.toFloat(), 8.0f);
    g.setColour (accent.withAlpha (0.55f));
    g.drawRoundedRectangle (b.toFloat().reduced (0.5f), 8.0f, 1.4f);
    // title chip
    g.setColour (accent);
    g.setFont (juce::FontOptions (12.0f, juce::Font::bold));
    g.drawText (title, b.getX() + 12, b.getY() + 5, b.getWidth() - 24, 14,
                juce::Justification::left);
}

void MainComponent::drawFlowArrow (juce::Graphics& g, juce::Point<int> from,
                                   juce::Point<int> to, juce::Colour c) const
{
    g.setColour (c);
    juce::Line<float> line (from.toFloat(), to.toFloat());
    g.drawArrow (line, 2.4f, 9.0f, 9.0f);
}

void MainComponent::paint (juce::Graphics& g)
{
    g.fillAll (juce::Colour (0xff20242b));
    g.setColour (juce::Colours::white);
    g.setFont (juce::FontOptions (18.0f, juce::Font::bold));
    g.drawText ("VST TestBench", 16, 10, getWidth() - 300, 26, juce::Justification::left);
    if (controlPort > 0)
    {
        g.setColour (juce::Colours::grey);
        g.setFont (juce::FontOptions (11.0f));
        g.drawText ("AI control: 127.0.0.1:" + juce::String (controlPort), 150, 10, 220, 26,
                    juce::Justification::centredLeft);
        g.setColour (juce::Colours::white);
    }

    const juce::Colour cSrc (0xff5fb0e0), cProc (0xffe0a35f), cFx (0xff9a5fe0),
                       cOut (0xff5fe08a);
    drawStageBox (g, boxSource,  "SOURCE  (switchable)",         cSrc);
    drawStageBox (g, boxProcess, "PROCESS  (offline render chain)", cProc);
    drawStageBox (g, boxMixer,   "MIXER  (tracks -> master)",    juce::Colour (0xff5fe0d0));
    drawStageBox (g, boxFx,      "MASTER FX  VST3",              cFx);

    // OUT terminal
    if (! boxOut.isEmpty())
    {
        g.setColour (juce::Colour (0xff262b34));
        g.fillRoundedRectangle (boxOut.toFloat(), 8.0f);
        g.setColour (cOut.withAlpha (0.6f));
        g.drawRoundedRectangle (boxOut.toFloat().reduced (0.5f), 8.0f, 1.4f);
        g.setColour (cOut);
        g.setFont (juce::FontOptions (12.0f, juce::Font::bold));
        g.drawText ("OUT", boxOut.getX(), boxOut.getY() + 10, boxOut.getWidth(), 14,
                    juce::Justification::centred);
        g.setFont (juce::FontOptions (20.0f, juce::Font::bold));
        g.drawText (juce::CharPointer_UTF8 ("\xe2\x96\xba\xe2\x96\xba"),
                    boxOut.getX(), boxOut.getY() + 26, boxOut.getWidth(), 22,
                    juce::Justification::centred);
    }

    // connectors between stages
    auto midX = [] (juce::Rectangle<int> r) { return juce::Point<int> (r.getCentreX(), 0); };
    if (! boxSource.isEmpty() && ! boxProcess.isEmpty())
        drawFlowArrow (g, { boxSource.getCentreX(), boxSource.getBottom() },
                          { boxProcess.getCentreX(), boxProcess.getY() }, cSrc.withAlpha (0.8f));
    if (! boxProcess.isEmpty() && ! boxMixer.isEmpty())
        drawFlowArrow (g, { boxProcess.getCentreX(), boxProcess.getBottom() },
                          { boxProcess.getCentreX(), boxMixer.getY() }, cProc.withAlpha (0.8f));
    if (! boxMixer.isEmpty() && ! boxFx.isEmpty())
        drawFlowArrow (g, { boxMixer.getCentreX(), boxMixer.getBottom() },
                          { boxMixer.getCentreX(), boxFx.getY() }, juce::Colour (0xff5fe0d0).withAlpha (0.8f));
    if (! boxFx.isEmpty() && ! boxOut.isEmpty())
        drawFlowArrow (g, { boxFx.getRight(), boxFx.getCentreY() },
                          { boxOut.getX(), boxOut.getCentreY() }, cFx.withAlpha (0.8f));
    juce::ignoreUnused (midX);
}

void MainComponent::resized()
{
    auto full = getLocalBounds().reduced (14);

    // --- top utility bar: title (painted) + settings on the right ---
    {
        auto top = full.removeFromTop (30);
        resetAudioButton.setBounds (top.removeFromRight (100));
        top.removeFromRight (6);
        audioSettingsButton.setBounds (top.removeFromRight (150));
        top.removeFromRight (6);
        diagLogButton.setBounds (top.removeFromRight (66));
        top.removeFromRight (4);
        noSoundButton.setBounds (top.removeFromRight (80));
        top.removeFromRight (4);
        midiMonitorButton.setBounds (top.removeFromRight (96));
        top.removeFromRight (6);
        top.removeFromLeft (300);                       // title + AI control port (painted)
        diagLabel.setBounds (top);
    }
    full.removeFromTop (10);

    statusLabel.setBounds (full.removeFromBottom (22));
    full.removeFromBottom (6);

    const int arrow = 20;    // vertical gap between stages for the connector arrow
    const int pad   = 26;    // inside padding below a box title
    auto rowIn = [] (juce::Rectangle<int>& a, int h)
                 { auto r = a.removeFromTop (h); a.removeFromTop (6); return r; };

    // ===== SOURCE box (top, fixed height) =====================================
    const int srcH = 6 + 20 + 30 + 6 + 30 + 6 + 22 + 6 + 28 + 6 + 30 + 6 + 24 + 6 + 28 + 8;
    boxSource = full.removeFromTop (srcH);
    {
        auto in = boxSource.reduced (12);
        in.removeFromTop (pad - 12);
        {
            auto r = rowIn (in, 26);
            sourceLabel.setBounds (r.removeFromLeft (60));
            sourceCombo.setBounds (r.removeFromLeft (200));
            r.removeFromLeft (10);
            autoBackendButton.setBounds (r);
        }
        {   // instrument
            auto r = rowIn (in, 28);
            loadInstButton.setBounds (r.removeFromLeft (120));
            r.removeFromLeft (6); instEditorButton.setBounds (r.removeFromLeft (80));
            r.removeFromLeft (6); clearInstButton.setBounds (r.removeFromLeft (100));
            r.removeFromLeft (10); instLabel.setBounds (r);
        }
        {   // MIDI file / bounce + take recorder
            auto r = rowIn (in, 28);
            openMidiButton.setBounds (r.removeFromLeft (130));
            r.removeFromLeft (6); midiRecButton.setBounds (r.removeFromLeft (90));
            r.removeFromLeft (6); mpeButton.setBounds (r.removeFromLeft (56));
            r.removeFromLeft (8); midiStatusLabel.setBounds (r);
        }
        {   // file player transport
            auto r = rowIn (in, 28);
            openFileButton.setBounds (r.removeFromLeft (130));
            r.removeFromLeft (6); playButton.setBounds (r.removeFromLeft (70));
            r.removeFromLeft (6); stopButton.setBounds (r.removeFromLeft (62));
            r.removeFromLeft (6); loopButton.setBounds (r.removeFromLeft (64));
            r.removeFromLeft (10); timeLabel.setBounds (r.removeFromRight (104));
            posSlider.setBounds (r);
        }
        {   // routing: live input pair + MIDI thru to hardware
            auto r = rowIn (in, 24);
            inputPairLabel.setBounds (r.removeFromLeft (86));
            inputPairCombo.setBounds (r.removeFromLeft (110));
            r.removeFromLeft (12);
            midiOutLabel.setBounds (r.removeFromLeft (110));
            midiOutCombo.setBounds (r.removeFromLeft (r.getWidth() - 170));
            r.removeFromLeft (6); midiThruButton.setBounds (r);
        }
    }
    full.removeFromTop (arrow);

    // ===== FX box (bottom, fixed) + OUT terminal =============================
    const int fxH = pad + 30 + 6 + 30 + 6 + 22 + 10;
    auto fxStrip = full.removeFromBottom (fxH);
    boxOut = fxStrip.removeFromRight (74).reduced (0, 14);
    fxStrip.removeFromRight (arrow);           // arrow gap to OUT
    boxFx = fxStrip;
    {
        auto in = boxFx.reduced (12);
        in.removeFromTop (pad - 12);
        {
            auto r = rowIn (in, 28);
            recentLabel.setBounds (r.removeFromLeft (100));
            recentCombo.setBounds (r.removeFromLeft (r.getWidth() - 130));
            r.removeFromLeft (6); loadButton.setBounds (r);
        }
        {
            auto r = rowIn (in, 28);
            editorButton.setBounds (r.removeFromLeft (80));
            r.removeFromLeft (6); bypassButton.setBounds (r.removeFromLeft (100));
            r.removeFromLeft (6); clearButton.setBounds (r.removeFromLeft (100));
            r.removeFromLeft (10); pluginLabel.setBounds (r);
        }
    }
    full.removeFromBottom (arrow);

    // ===== MIXER box (tracks -> master), above the FX box (the master insert) =====
    boxMixer = full.removeFromBottom (mixerHeight);
    if (mixerPanel != nullptr)
        mixerPanel->setBounds (boxMixer.reduced (12).withTrimmedTop (pad - 12));
    full.removeFromBottom (arrow);

    // ===== PROCESS box (fills the middle: PRE-RENDER + GPU chain) =============
    boxProcess = full;
    {
        auto in = boxProcess.reduced (12);
        in.removeFromTop (pad - 12);
        {
            auto r = rowIn (in, 26);
            preRenderButton.setBounds (r.removeFromLeft (120));
            r.removeFromLeft (8); renderLabel.setBounds (r);
        }
        {
            auto r = rowIn (in, 26);
            gpuFxButton.setBounds (r.removeFromLeft (120));
            r.removeFromLeft (8); gpuStatusLabel.setBounds (r);
        }
        fileLabel.setBounds (in.removeFromBottom (20));
        in.removeFromBottom (4);

        if (! gpuModules.empty())
        {
            gpuViewport.setBounds (in);
            const int contentH = gpuPanelContentHeight();
            const int holderW = in.getWidth() - (contentH > in.getHeight() ? 14 : 0);
            gpuPanelHolder.setSize (holderW, contentH);
            int y = 0;
            for (auto& gm : gpuModules)
            {
                gm.enable->setBounds (0, y, holderW - 4, 24);
                y += 28;
                const int n = (int) gm.controls.size();
                const int rows = (n + 1) / 2;
                const int colW = holderW / 2;
                for (int i = 0; i < n; ++i)
                {
                    auto cell = juce::Rectangle<int> ((i % 2) * colW, y + (i / 2) * 26,
                                                      colW - 10, 22);
                    auto& c = gm.controls[(size_t) i];
                    if (c.type == "bool")
                        c.toggle->setBounds (cell);
                    else if (c.type == "choice")
                    {
                        c.label->setBounds (cell.removeFromLeft (60));
                        c.combo->setBounds (cell);
                    }
                    else
                    {
                        c.label->setBounds (cell.removeFromLeft (118));
                        c.slider->setBounds (cell);
                    }
                }
                y += rows * 26 + 6;
            }
        }
        else
            gpuViewport.setBounds ({});
    }
}
