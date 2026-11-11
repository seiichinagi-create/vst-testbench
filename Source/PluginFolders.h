#pragma once

#include <juce_core/juce_core.h>

#if JUCE_WINDOWS
 #include <windows.h>
 #pragma comment (lib, "version.lib")
#endif

//==============================================================================
// The VST3 bundles installed in a folder, each with the name of its maker, found WITHOUT loading any plug-in code.
//
// Why: scanning a module means loading it (its code runs in this process), so a bad plug-in can take the bench down,
// and a big shell (Waves, 620 classes) takes minutes. Grouping the folder by maker first lets the user scan one maker
// at a time: a crash or a slow module is then confined to one small, named batch.
//
// Where the maker name comes from, first hit wins:
//   1. Contents/Resources/moduleinfo.json "Vendor" (newer VST3 SDK bundles; ~1 in 10 here)
//   2. CompanyName in the Windows version resource of the binary (most commercial plug-ins)
//   3. the sub-folder the bundle sits in (MeldaProduction\, iZotope\, ...)
//   4. "(unknown maker)"
//==============================================================================
namespace pluginfolders
{
    struct Bundle
    {
        juce::String path;    // full path of the .vst3 (a folder bundle or a single file)
        juce::String maker;
    };

    inline juce::String tidyMaker (juce::String s)
    {
        s = s.trim();
        // the same maker is spelled with and without its company form; drop the form so they group together
        for (const char* suffix : { " Co., Ltd.", ", Inc.", " Inc.", " GmbH", " Ltd.", " Ltd", " AB", " Corporation", " LLC", " S.A.", " SAS" })
            if (s.endsWithIgnoreCase (suffix))
                s = s.dropLastCharacters ((int) strlen (suffix)).trim();
        // the user's own plug-ins carry several vendor names (user decision 2026-11-11): one group, "SN Plugins"
        for (const char* own : { "Seiichi Nagi", "SeiNagi", "3Face", "Roland12Bits", "Roland12Bit",
                                 "ZappaLabs", "FripperLabs", "EasyNthe", "RETROPHIE", "YourName", "YourStudio" })
            if (s.equalsIgnoreCase (own))
                return "SN Plugins";
        return s;
    }

    inline juce::String vendorFromModuleInfo (const juce::File& bundle)
    {
        const auto info = bundle.getChildFile ("Contents").getChildFile ("Resources").getChildFile ("moduleinfo.json");
        if (! info.existsAsFile())
            return {};
        // moduleinfo.json is JSON5 (comments, trailing commas), which juce::JSON may reject: read the one field by hand
        const auto text = info.loadFileAsString();
        const int key = text.indexOf ("\"Vendor\"");
        if (key < 0)
            return {};
        const int open = text.indexOfChar (text.indexOfChar (key, ':') + 1, '"');
        const int close = open >= 0 ? text.indexOfChar (open + 1, '"') : -1;
        return close > open ? text.substring (open + 1, close) : juce::String();
    }

    inline juce::File binaryOf (const juce::File& bundle)
    {
        if (bundle.existsAsFile())
            return bundle;   // an old single-file .vst3 (a renamed dll)
        const auto dir = bundle.getChildFile ("Contents").getChildFile ("x86_64-win");
        const auto named = dir.getChildFile (bundle.getFileName());
        if (named.existsAsFile())
            return named;
        const auto any = dir.findChildFiles (juce::File::findFiles, false, "*.vst3");
        return any.isEmpty() ? juce::File() : any.getFirst();
    }

    inline juce::String companyFromVersionInfo (const juce::File& binary)
    {
       #if JUCE_WINDOWS
        if (! binary.existsAsFile())
            return {};
        const auto path = binary.getFullPathName();
        DWORD handle = 0;
        const DWORD size = GetFileVersionInfoSizeW (path.toWideCharPointer(), &handle);
        if (size == 0)
            return {};
        juce::HeapBlock<char> data (size);
        if (! GetFileVersionInfoW (path.toWideCharPointer(), 0, size, data.get()))
            return {};

        juce::StringArray blocks;
        struct LangCp { WORD lang, cp; };
        LangCp* tr = nullptr;
        UINT trLen = 0;
        if (VerQueryValueW (data.get(), L"\\VarFileInfo\\Translation", (LPVOID*) &tr, &trLen) && tr != nullptr)
            for (UINT i = 0; i < trLen / sizeof (LangCp); ++i)
                blocks.add (juce::String::toHexString ((int) tr[i].lang).paddedLeft ('0', 4)
                            + juce::String::toHexString ((int) tr[i].cp).paddedLeft ('0', 4));
        blocks.addIfNotAlreadyThere ("040904b0");
        blocks.addIfNotAlreadyThere ("040904e4");

        for (const auto& b : blocks)
        {
            wchar_t* value = nullptr;
            UINT len = 0;
            const auto query = "\\StringFileInfo\\" + b + "\\CompanyName";
            if (VerQueryValueW (data.get(), query.toWideCharPointer(), (LPVOID*) &value, &len) && value != nullptr && len > 1)
            {
                const juce::String s (value);
                if (s.trim().isNotEmpty())
                    return s;
            }
        }
       #else
        juce::ignoreUnused (binary);
       #endif
        return {};
    }

    // One maker under a short and a long name (a sub-folder "Steinberg", a binary "Steinberg Media
    // Technologies"; a scanned "Waves", a binary "Waves Audio"): when one name is the other plus more words,
    // use the short one.
    inline void mergeMakerNames (std::vector<Bundle>& bundles)
    {
        juce::StringArray names;
        for (const auto& b : bundles) names.addIfNotAlreadyThere (b.maker, true);
        for (auto& b : bundles)
            for (const auto& n : names)
                if (n.length() < b.maker.length() && b.maker.startsWithIgnoreCase (n + " "))
                    { b.maker = n; break; }
    }

    // Every .vst3 under `root` (not inside another bundle), sorted by maker then name.
    inline std::vector<Bundle> listBundles (const juce::File& root)
    {
        std::vector<Bundle> result;
        std::function<void (const juce::File&, const juce::String&)> walk = [&] (const juce::File& dir, const juce::String& topFolder)
        {
            for (const auto& entry : juce::RangedDirectoryIterator (dir, false, "*", juce::File::findFilesAndDirectories))
            {
                const auto f = entry.getFile();
                if (f.getFileExtension().equalsIgnoreCase (".vst3"))
                {
                    auto maker = vendorFromModuleInfo (f);
                    if (maker.isEmpty()) maker = companyFromVersionInfo (binaryOf (f));
                    if (maker.isEmpty()) maker = topFolder;
                    maker = tidyMaker (maker);
                    result.push_back ({ f.getFullPathName(), maker.isNotEmpty() ? maker : juce::String ("(unknown maker)") });
                }
                else if (entry.isDirectory())
                {
                    walk (f, topFolder.isNotEmpty() ? topFolder : f.getFileName());
                }
            }
        };
        if (root.isDirectory())
            walk (root, {});

        mergeMakerNames (result);
        std::sort (result.begin(), result.end(), [] (const Bundle& a, const Bundle& b)
        {
            const int c = a.maker.compareIgnoreCase (b.maker);
            return c != 0 ? c < 0 : a.path.compareNatural (b.path) < 0;
        });
        return result;
    }
}
