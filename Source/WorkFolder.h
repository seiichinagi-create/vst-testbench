#pragma once

#include <juce_core/juce_core.h>

// A folder of its own for the files one bench writes for itself (decoded audio, GPU renders, bounces, bakes,
// rig jobs), removed with it. Two benches at once used to write the same names in %APPDATA%\VstTestBench,
// so one could play (or delete) the other's render.
class WorkFolder
{
public:
    explicit WorkFolder (const juce::File& root) : dir (root.getChildFile (juce::Uuid().toString()))
    {
        // what a crashed bench left; two weeks, so that one still running keeps its own
        const auto old = juce::Time::getCurrentTime() - juce::RelativeTime::days (14);
        for (const auto& f : root.findChildFiles (juce::File::findDirectories, false))
            if (f.getLastModificationTime() < old)
                f.deleteRecursively();
        dir.createDirectory();
    }

    ~WorkFolder()
    {
        if (! kept)
            dir.deleteRecursively();
    }

    juce::File folder() const
    {
        dir.createDirectory();
        return dir;
    }

    juce::File file (const juce::String& name) const { return folder().getChildFile (name); }

    // Something in it is to be read after the bench has closed (the job a plug-in crashed on).
    void keep() { kept = true; }

private:
    const juce::File dir;
    bool kept = false;

    JUCE_DECLARE_NON_COPYABLE (WorkFolder)
};
