#pragma once

#include <juce_core/juce_core.h>

// Converts a file JUCE has no decoder for (opus / m4a / alac ...) to a float WAV with ffmpeg.
// Blocks; returns the reason it failed, or an empty string.
inline juce::String decodeWithFfmpeg (const juce::File& source, const juce::File& dest,
                                      int limitMs = 120000, const juce::StringArray& ffmpeg = { "ffmpeg" })
{
    dest.deleteFile();
    juce::ChildProcess proc;
    juce::StringArray args (ffmpeg);
    args.addArray ({ "-y", "-i", source.getFullPathName(), "-acodec", "pcm_f32le", dest.getFullPathName() });
    if (! proc.start (args, 0))
        return "ffmpeg not found on PATH. Install ffmpeg or use wav/flac/mp3/ogg.";
    const bool finished = proc.waitForProcessToFinish (limitMs);
    if (! finished)
    {
        proc.kill();                          // or it goes on writing the file
        proc.waitForProcessToFinish (2000);
    }
    // a conversion that stopped half way leaves a file too: the exit code tells
    if (finished && proc.getExitCode() == 0 && dest.existsAsFile())
        return {};
    dest.deleteFile();
    return "ffmpeg conversion failed for " + source.getFileName()
           + (finished ? juce::String() : " (no end within " + juce::String (limitMs / 1000) + " s)");
}
