// Checks for the parts that share files and answers with other processes: the gpufx worker line
// (Source/GpuFxWorker.h), the ffmpeg fallback (Source/FfmpegDecode.h) and the work folder (Source/WorkFolder.h).
//
//     VstTestBenchCacheTest.exe <python.exe> tests/fake_gpufx.py

#include "GpuFxWorker.h"
#include "FfmpegDecode.h"
#if __has_include ("WorkFolder.h")
 #include "WorkFolder.h"
 #define HAS_WORK_FOLDER 1
#endif

#include <cstdio>

static int fails = 0;

static void check (const char* name, bool ok, const juce::String& detail = {})
{
    std::printf ("%-4s %-66s %s\n", ok ? "ok" : "FAIL", name, detail.toRawUTF8());
    std::fflush (stdout);
    fails += ok ? 0 : 1;
}

static bool pumpUntil (const std::function<bool()>& done, double limitSeconds = 20.0)
{
    const auto t0 = juce::Time::getMillisecondCounterHiRes();
    while (! done())
    {
        if (juce::Time::getMillisecondCounterHiRes() - t0 > limitSeconds * 1000.0)
            return false;
        juce::MessageManager::getInstance()->runDispatchLoopUntil (10);
    }
    return true;
}

struct Bench
{
    Bench (const juce::String& python, const juce::String& script, int port, const juce::File& folder) : dir (folder)
    {
        GpuFxWorker::Options o;
        o.port = port;
        o.python = python;
        o.script = script;
        o.renderLimitMs = 1000;
        worker = std::make_unique<GpuFxWorker> (o);
        worker->onSchemaReady = [this] (juce::var) { ++schemas; };
        worker->onRenderDone = [this] (bool good, juce::String i, juce::File, juce::File out)
        {
            ok = good; info = i; outFile = out; done = true;
        };
    }

    // what MainComponent::requestGpuRender does
    bool render (int n, double sleep, bool die = false)
    {
        auto* p = new juce::DynamicObject();
        p->setProperty ("n", n);
        p->setProperty ("sleep", sleep);
        if (die)
            p->setProperty ("die", true);
        done = false;
        worker->start();
        worker->requestRender (dir.getChildFile ("in.wav"), dir.getChildFile ("out" + juce::String (n) + ".wav"), juce::var (p));
        return pumpUntil ([this] { return done; });
    }

    bool isAnswerOf (int n) const { return ok && info.startsWith (juce::String (n) + ".0x") && outFile.loadFileAsString() == juce::String (n); }

    juce::File dir;
    std::unique_ptr<GpuFxWorker> worker;
    bool done = false, ok = false;
    int schemas = 0;
    juce::String info;
    juce::File outFile;
};

static void workerChecks (Bench& b, const char* whose)
{
    std::printf ("-- %s\n", whose);
    check ("a render answers", b.render (1, 0.0) && b.isAnswerOf (1), b.info);
    check ("a render over the limit is a failure", b.render (2, 2.5) && ! b.ok, b.info);
    check ("... the next answer is the next render's own", b.render (3, 0.0) && b.isAnswerOf (3), b.info);
    check ("... and the one after", b.render (4, 0.0) && b.isAnswerOf (4), b.info);
    check ("... the panel (the user's knobs) was built once", b.schemas == 1, juce::String (b.schemas));
}

int main (int argc, char* argv[])
{
    if (argc < 3)
        return 2;
    juce::ScopedJuceInitialiser_GUI init;
    const juce::String python (argv[1]);
    const auto script = juce::File::getCurrentWorkingDirectory().getChildFile (argv[2]).getFullPathName();
    juce::TemporaryFile tmp;
    const auto dir = tmp.getFile();
    dir.createDirectory();

    {
        Bench b (python, script, 18765, dir);
        workerChecks (b, "a worker the bench started");
        check ("a worker that dies is a failure", b.render (5, 0.0, true) && ! b.ok, b.info);
        check ("... the next render has a new worker", b.render (6, 0.0) && b.isAnswerOf (6), b.info);
    }
    {
        juce::ChildProcess other;
        other.start (juce::StringArray { python, script, "--serve", "--port", "18766" }, 0);
        juce::Thread::sleep (1500);
        Bench b (python, script, 18766, dir);
        workerChecks (b, "a worker somebody else started");
        b.worker = nullptr;
        check ("... is left running", other.isRunning());
        other.kill();
    }

    std::printf ("-- ffmpeg fallback\n");
    const auto dest = dir.getChildFile ("decoded.wav");
    auto e = decodeWithFfmpeg (dir.getChildFile ("a.m4a"), dest, 5000, { python, script, "fake-ffmpeg", "partial" });
    check ("a failed conversion that left half a file is a failure", e.isNotEmpty(), e);
    const auto t0 = juce::Time::getMillisecondCounterHiRes();
    e = decodeWithFfmpeg (dir.getChildFile ("a.m4a"), dest, 1500, { python, script, "fake-ffmpeg", "hang" });
    check ("a conversion that hangs is a failure at the limit", e.isNotEmpty() && juce::Time::getMillisecondCounterHiRes() - t0 < 5000.0, e);
    check ("... and no longer writes its file", ! dest.existsAsFile() || dest.deleteFile());

   #if HAS_WORK_FOLDER
    std::printf ("-- work folder\n");
    const auto root = dir.getChildFile ("work");
    const auto stale = root.getChildFile ("stale");
    stale.createDirectory();
    stale.getChildFile ("gpu_cache_0001.wav").replaceWithText ("old");
    juce::ChildProcess age;         // juce::File cannot set the time of a folder on Windows
    age.start (juce::StringArray { python, "-c", "import os,sys,time;t=time.time()-15*86400;os.utime(sys.argv[1],(t,t))", stale.getFullPathName() }, 0);
    age.waitForProcessToFinish (10000);
    juce::File first, kept;
    {
        WorkFolder a (root), b (root);
        first = a.file ("gpu_cache_0001.wav");
        check ("two benches never share a cache file", first != b.file ("gpu_cache_0001.wav"));
        first.replaceWithText ("x");
        b.keep();
        kept = b.file ("rig_job.json");
        kept.replaceWithText ("{}");
    }
    check ("the folder goes with the bench", ! first.getParentDirectory().exists());
    check ("... unless something in it is to be read later", kept.existsAsFile());
    check ("what a crashed bench left long ago is removed", ! stale.exists());
   #endif

    dir.deleteRecursively();
    std::printf ("%d failed\n", fails);
    return fails == 0 ? 0 : 1;
}
