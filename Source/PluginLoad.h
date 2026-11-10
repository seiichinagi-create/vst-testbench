#pragma once

#include <juce_audio_processors/juce_audio_processors.h>

//==============================================================================
// Creating a plug-in instance from a description, checked against the class it actually made.
//
// Why: a VST3 "shell" module (Waves WaveShell: one .vst3, one factory, hundreds of classes) can reorder its class
// list once the host gives the factory a host context. JUCE 8.0.13 (VST3ModuleHandle::create) picks the class index
// by name + uid BEFORE it calls IPluginFactory3::setHostContext, then reads getClassInfo (index) again AFTER it and
// instantiates whatever class sits there now. In a process where the module was not loaded yet this made, for
// WaveShell1-VST3 17.1 (620 classes):  "C1 comp Stereo" -> H-Comp Mono,  "Abbey Road Chambers Stereo" -> JJP-Guitars
// Mono/Stereo,  "H-Delay Stereo" -> Center Stereo.  No error: the wrong plug-in loads and processes audio.
//
// Fix (host side, JUCE untouched): compare the uid of the instance with the uid asked for. On a mismatch, create it
// again while the wrong instance is still alive: that keeps the module loaded with its host context set, so the
// class list no longer moves and JUCE finds the right index. Then the wrong instance is dropped.
//==============================================================================
namespace pluginload
{
    inline bool isWantedClass (juce::AudioPluginInstance& instance, const juce::PluginDescription& wanted)
    {
        if (wanted.pluginFormatName != "VST3" || (wanted.uniqueId == 0 && wanted.deprecatedUid == 0))
            return true;
        const auto got = instance.getPluginDescription();
        return got.uniqueId == wanted.uniqueId || (wanted.deprecatedUid != 0 && got.deprecatedUid == wanted.deprecatedUid);
    }

    // Takes the instance the format manager made for `wanted` and returns it if it is the right class, else a
    // fresh instance that is (nullptr with `error` set if even the retry is wrong).
    inline std::unique_ptr<juce::AudioPluginInstance> ensureWantedClass (std::unique_ptr<juce::AudioPluginInstance> first,
                                                                         juce::AudioPluginFormatManager& formats,
                                                                         const juce::PluginDescription& wanted,
                                                                         double rate, int block, juce::String& error)
    {
        if (first == nullptr || isWantedClass (*first, wanted))
            return first;

        const auto madeName = first->getName();
        for (int attempt = 0; attempt < 2; ++attempt)
        {
            juce::String err;
            auto again = formats.createPluginInstance (wanted, rate, block, err);   // `first` still holds the module
            if (again != nullptr && isWantedClass (*again, wanted))
                return again;
        }
        error = "asked for \"" + wanted.name + "\" but the module made \"" + madeName + "\" (VST3 shell class list moved)";
        return nullptr;
    }

    inline std::unique_ptr<juce::AudioPluginInstance> create (juce::AudioPluginFormatManager& formats,
                                                              const juce::PluginDescription& wanted,
                                                              double rate, int block, juce::String& error)
    {
        auto first = formats.createPluginInstance (wanted, rate, block, error);
        return ensureWantedClass (std::move (first), formats, wanted, rate, block, error);
    }
}
