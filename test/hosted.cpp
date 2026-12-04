// PhonePlay hosted proof: loads the built Linux .vst3 through
// VST3PluginFormat, checks the name and editor, and proves the plugin's
// own web server answers an HTTP GET / on the port it bound.
// Usage: phoneplay-hosted <path to the .vst3 bundle>
//
// Note: the hosted editor is a VST3PluginWindow wrapper, so the real
// proof of the UI is the in-process test (harness ui mode); this proof
// covers the load, the name, the editor size and the live server.

#include <juce_audio_processors/juce_audio_processors.h>
#include <juce_audio_utils/juce_audio_utils.h>
#include <juce_gui_basics/juce_gui_basics.h>
#include <cstdio>
#include <csignal>
#include <string>

static int failures = 0;

static void check (bool ok, const char* name)
{
    std::printf ("[%s] %s\n", ok ? "PASS" : "FAIL", name);
    std::fflush (stdout);
    if (! ok) ++failures;
}

int main (int argc, char** argv)
{
#ifndef _WIN32
    std::signal (SIGPIPE, SIG_IGN);
#endif
    juce::ScopedJuceInitialiser_GUI juceInit;
    if (argc < 2)
    {
        std::printf ("usage: phoneplay-hosted <path to PhonePlay v1.vst3>\n");
        return 2;
    }

    juce::VST3PluginFormat format;
    juce::OwnedArray<juce::PluginDescription> descriptions;
    format.findAllTypesForFile (descriptions, argv[1]);
    check (descriptions.size() > 0, "hosted: plugin found in the bundle");
    if (descriptions.isEmpty())
    {
        std::printf ("failures: %d\n", failures);
        return 1;
    }
    check (descriptions[0]->name == "PhonePlay v3", "hosted: name is PhonePlay v3");
    check (descriptions[0]->version == "3.0.0", "hosted: version is 3.0.0");

    juce::String error;
    std::unique_ptr<juce::AudioPluginInstance> instance (
        format.createInstanceFromDescription (*descriptions[0], 44100.0, 512, error));
    check (instance != nullptr, "hosted: instance created");
    if (instance == nullptr)
    {
        std::printf ("error: %s\n", error.toRawUTF8());
        std::printf ("failures: %d\n", failures);
        return 1;
    }
    instance->prepareToPlay (44100.0, 512);

    std::unique_ptr<juce::AudioProcessorEditor> ed (instance->createEditor());
    check (ed != nullptr, "hosted: editor exists");
    if (ed != nullptr)
        check (ed->getWidth() == 360 && ed->getHeight() == 400, "hosted: editor 360x400");
    // No addToDesktop: showing the hosted editor under Xvfb segfaults
    // in the X11 window code (the VST3 wrapper editor). The real UI
    // proof is the in-process offscreen render (harness ui mode).

    // The plugin's server starts in its constructor. Probe port 8080
    // (then 8081..8090) for the phone page.
    bool pageOk = false;
    for (int port = 8080; port <= 8090 && ! pageOk; ++port)
    {
        juce::StreamingSocket socket;
        if (! socket.connect ("127.0.0.1", port, 500)) continue;
        juce::String req = "GET / HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n";
        socket.write (req.toRawUTF8(), (int) req.getNumBytesAsUTF8());
        juce::String resp;
        char buf[4096];
        auto deadline = juce::Time::getCurrentTime() + juce::RelativeTime::seconds (2.0);
        while (juce::Time::getCurrentTime() < deadline)
        {
            int ready = socket.waitUntilReady (true, 50);
            if (ready < 0) break;
            if (ready == 0) continue;
            int n = socket.read (buf, (int) sizeof (buf), false);
            if (n <= 0) break;
            resp += juce::String (buf, n);
        }
        if (resp.contains ("200 OK") && resp.contains ("PhonePlay v3"))
        {
            pageOk = true;
            std::printf ("hosted: phone page served on port %d\n", port);
        }
        socket.close();
    }
    check (pageOk, "hosted: plugin server answers GET / with the phone page");

    instance->releaseResources();
    std::printf ("failures: %d\n", failures);
    return failures == 0 ? 0 : 1;
}
