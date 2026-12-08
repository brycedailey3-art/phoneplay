// PhonePlay v4 harness: drives the processor in-process and proves the
// audio path and the web server end to end.
// Usage: phoneplay-test        -> audio + server tests (no display needed)
//        phoneplay-test ui     -> editor render test (run under xvfb-run)
//
// The test client speaks raw HTTP over a StreamingSocket, so it checks
// the phone page, the play/stop/status commands and the MP3 stream.

#include "../PhonePlay.cpp"

#include <cstdio>
#include <cmath>
#include <csignal>
#include <cerrno>
#include <string>
#include <vector>
#ifndef _WIN32
 #include <sys/socket.h>
 #include <netinet/in.h>
 #include <arpa/inet.h>
 #include <unistd.h>
#endif

static constexpr double kSr = 44100.0;
static constexpr int kBlock = 512;

static int failures = 0;

static void check (bool ok, const char* name)
{
    std::printf ("[%s] %s\n", ok ? "PASS" : "FAIL", name);
    if (! ok) ++failures;
}

static void pumpMessages (int ms)
{
    // The phone command path is thread-safe, so no message pump is
    // needed; a plain sleep lets the connection thread apply the call.
    juce::Thread::sleep (ms);
}

// A tiny raw HTTP client.
struct TestClient
{
    std::unique_ptr<juce::StreamingSocket> socket;
    // Bytes already read from the socket but not yet consumed. A read
    // can pull bytes past the header blank line in the same TCP
    // segment; they wait here for the next read.
    std::vector<uint8_t> pending;

    bool connectTo (const juce::String& host, int port)
    {
        socket = std::make_unique<juce::StreamingSocket>();
        return socket->connect (host, port, 3000);
    }

    bool writeAll (const juce::String& s)
    {
        return socket->write (s.toRawUTF8(), (int) s.getNumBytesAsUTF8())
               == (int) s.getNumBytesAsUTF8();
    }

    // Reads HTTP headers only, up to the blank line. Any bytes past the
    // blank line (MP3 data in the same segment) stay in pending.
    juce::String readHttpHeaders (int timeoutMs = 3000)
    {
        auto deadline = juce::Time::getCurrentTime() + juce::RelativeTime::milliseconds (timeoutMs);
        char buf[1024];
        while (juce::Time::getCurrentTime() < deadline)
        {
            if (! pending.empty())
            {
                juce::String all = juce::String::fromUTF8 (
                    (const char*) pending.data(), (int) pending.size());
                int idx = all.indexOf ("\r\n\r\n");
                if (idx >= 0)
                {
                    juce::String headers = all.substring (0, idx + 4);
                    size_t used = (size_t) idx + 4;
                    pending.erase (pending.begin(), pending.begin() + (long) used);
                    return headers;
                }
            }
            int ready = socket->waitUntilReady (true, 50);
            if (ready < 0) break;
            if (ready == 0) continue;
            int n = socket->read (buf, (int) sizeof (buf), false);
            if (n <= 0) break;
            pending.insert (pending.end(), buf, buf + n);
        }
        juce::String all;
        if (! pending.empty())
            all = juce::String::fromUTF8 ((const char*) pending.data(), (int) pending.size());
        pending.clear();
        return all;
    }

    // Reads until the socket closes or the deadline passes.
    juce::String readAll (int timeoutMs = 3000)
    {
        juce::String out;
        auto deadline = juce::Time::getCurrentTime() + juce::RelativeTime::milliseconds (timeoutMs);
        char buf[4096];
        while (juce::Time::getCurrentTime() < deadline)
        {
            int ready = socket->waitUntilReady (true, 50);
            if (ready < 0) break;
            if (ready == 0) continue;
            int n = socket->read (buf, (int) sizeof (buf), false);
            if (n <= 0) break;
            out += juce::String (buf, n);
        }
        return out;
    }

    // Reads raw bytes until the deadline passes (the MP3 stream never
    // closes on its own). Drains the pending buffer first, so bytes
    // the header read pulled in are not lost.
    void readBytes (std::vector<uint8_t>& out, int timeoutMs = 3000)
    {
        auto deadline = juce::Time::getCurrentTime() + juce::RelativeTime::milliseconds (timeoutMs);
        uint8_t buf[8192];
        while (juce::Time::getCurrentTime() < deadline)
        {
            if (! pending.empty())
            {
                out.insert (out.end(), pending.begin(), pending.end());
                pending.clear();
                continue;
            }
            int ready = socket->waitUntilReady (true, 50);
            if (ready < 0) break;
            if (ready == 0) continue;
            int n = socket->read (buf, (int) sizeof (buf), false);
            if (n <= 0) break;
            out.insert (out.end(), buf, buf + n);
        }
    }
};

static void fillSine (juce::AudioBuffer<float>& buf, double& phase)
{
    for (int ch = 0; ch < buf.getNumChannels(); ++ch)
        for (int i = 0; i < buf.getNumSamples(); ++i)
        {
            buf.setSample (ch, i, (float) (0.5 * std::sin (phase)));
            phase += 2.0 * juce::MathConstants<double>::pi * 440.0 / kSr;
        }
}

static float peakOf (const juce::AudioBuffer<float>& buf)
{
    float peak = 0.0f;
    for (int ch = 0; ch < buf.getNumChannels(); ++ch)
        for (int i = 0; i < buf.getNumSamples(); ++i)
            peak = juce::jmax (peak, std::abs (buf.getSample (ch, i)));
    return peak;
}

static bool waitForPlaying (PhonePlayProcessor& proc, bool want, int timeoutMs = 2000)
{
    auto deadline = juce::Time::getCurrentTime() + juce::RelativeTime::milliseconds (timeoutMs);
    while (juce::Time::getCurrentTime() < deadline)
    {
        if (proc.isPlaying() == want) return true;
        pumpMessages (10);
    }
    return proc.isPlaying() == want;
}

#ifndef _WIN32
// Build an mDNS query packet for one question (in memory, no socket).
static std::vector<uint8_t> mdnsBuildQueryPacket (const std::string& name, uint16_t qtype)
{
    std::vector<uint8_t> q;
    mdnsAppendU16 (q, 0);
    mdnsAppendU16 (q, 0);
    mdnsAppendU16 (q, 1);
    mdnsAppendU16 (q, 0);
    mdnsAppendU16 (q, 0);
    mdnsAppendU16 (q, 0);
    mdnsAppendName (q, name);
    mdnsAppendU16 (q, qtype);
    mdnsAppendU16 (q, 1);
    return q;
}

// Send one mDNS query (unicast to the responder) and read the reply.
// Returns 1 on a reply, 0 when the sandbox blocks UDP sends (EPERM),
// -1 on any other failure.
static int mdnsQuery (const std::string& name, uint16_t qtype, std::vector<uint8_t>& response)
{
    int s = socket (AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s < 0) return -1;
    timeval tv{ 1, 0 };
    setsockopt (s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof (tv));
    auto q = mdnsBuildQueryPacket (name, qtype);
    sockaddr_in dest{};
    dest.sin_family = AF_INET;
    dest.sin_port = htons (5353);
    dest.sin_addr.s_addr = inet_addr ("127.0.0.1");
    if (sendto (s, q.data(), q.size(), 0, (sockaddr*) &dest, sizeof (dest)) < 0)
    {
        int err = errno;
        ::close (s);
        return (err == EPERM || err == EACCES) ? 0 : -1;
    }
    uint8_t buf[1500];
    int n = (int) recvfrom (s, buf, sizeof (buf), 0, nullptr, nullptr);
    ::close (s);
    if (n <= 0) return -1;
    response.assign (buf, buf + n);
    return 1;
}

// The A record IP for phoneplay.local in a response packet, or "".
static std::string mdnsFindARecord (const uint8_t* data, int len)
{
    if (len < 12) return "";
    uint16_t an = mdnsReadU16 (data, 6);
    uint16_t qd = mdnsReadU16 (data, 4);
    int offset = 12;
    for (int i = 0; i < qd; ++i)
    {
        std::string name;
        if (! mdnsReadName (data, len, offset, name)) return "";
        offset += 4;
    }
    for (int i = 0; i < an; ++i)
    {
        std::string name;
        if (! mdnsReadName (data, len, offset, name)) return "";
        if (offset + 10 > len) return "";
        uint16_t type = mdnsReadU16 (data, offset);
        uint16_t rdlen = mdnsReadU16 (data, offset + 8);
        offset += 10;
        if (offset + rdlen > len) return "";
        if (type == 1 && rdlen == 4 && mdnsLower (name) == "phoneplay.local")
        {
            char buf[64];
            std::snprintf (buf, sizeof (buf), "%u.%u.%u.%u",
                           data[offset], data[offset + 1], data[offset + 2], data[offset + 3]);
            return buf;
        }
        offset += rdlen;
    }
    return "";
}
#endif

int main (int argc, char** argv)
{
#ifndef _WIN32
    // Same SIGPIPE hazard as the plugin: a write to a closed socket
    // must fail, not kill the test.
    std::signal (SIGPIPE, SIG_IGN);
#endif
    juce::ScopedJuceInitialiser_GUI juceInit;
    bool uiMode = (argc > 1 && std::string (argv[1]) == "ui");

    PhonePlayProcessor proc;
    proc.prepareToPlay (kSr, kBlock);

    if (uiMode)
    {
        // Editor render test: paint the editor to an offscreen image
        // (no desktop window, so no X11 interaction) and save the proof.
        std::unique_ptr<juce::AudioProcessorEditor> ed (proc.createEditor());
        check (ed != nullptr, "ui: editor exists");
        check (ed->getWidth() == 360 && ed->getHeight() == 400, "ui: editor 360x400");
        juce::Image img (juce::Image::RGB, ed->getWidth(), ed->getHeight(), true);
        {
            juce::Graphics g (img);
            ed->paintEntireComponent (g, false);
        }
        // QR code: the URL encodes to a valid QR (finder patterns
        // present), and the rendered editor shows the black modules.
        {
            qrcodegen::QrCode qr = qrcodegen::QrCode::encodeText (
                proc.getURL().toRawUTF8(), qrcodegen::QrCode::Ecc::MEDIUM);
            int size = qr.getSize();
            check (size >= 21 && size <= 45, "qr: URL encodes to a QR code");
            auto finderOk = [&] (int ox, int oy)
            {
                for (int y = 0; y < 7; ++y)
                    for (int x = 0; x < 7; ++x)
                    {
                        bool edge = (x == 0 || x == 6 || y == 0 || y == 6);
                        bool centre = (x >= 2 && x <= 4 && y >= 2 && y <= 4);
                        if (qr.getModule (ox + x, oy + y) != (edge || centre)) return false;
                    }
                return true;
            };
            check (finderOk (0, 0) && finderOk (size - 7, 0) && finderOk (0, size - 7),
                   "qr: finder patterns are correct");
            int black = 0;
            for (int y = 104; y < 274; ++y)
                for (int x = 95; x < 265; ++x)
                    if (img.getPixelAt (x, y) == juce::Colours::black) ++black;
            check (black > 2000, "qr: the QR code paints in the editor");
            std::printf ("qr: %dx%d modules, black pixels in the QR area %d\n", size, size, black);
        }
        // Version label: the top strip must carry the "PhonePlay v3"
        // text, so the loaded build is readable at a glance.
        {
            juce::Colour bg = img.getPixelAt (0, 0);
            int labelPixels = 0;
            for (int y = 4; y < 34; ++y)
                for (int x = 0; x < img.getWidth(); ++x)
                    if (img.getPixelAt (x, y) != bg) ++labelPixels;
            std::printf ("ui: version label pixels %d\n", labelPixels);
            check (labelPixels > 50, "ui: the PhonePlay v4 label paints");
        }
        // mDNS: the responder must be up so the .local name resolves.
        for (int i = 0; i < 20 && ! proc.isMdnsRunning(); ++i)
            juce::Thread::sleep (100);
        check (proc.isMdnsRunning(), "mdns: responder is running");
        std::printf ("mdns: %s\n", proc.getMdnsUrl().toRawUTF8());
        juce::Colour bg = img.getPixelAt (0, 0);
        int nonBg = 0;
        int orange = 0;
        for (int y = 0; y < img.getHeight(); ++y)
            for (int x = 0; x < img.getWidth(); ++x)
            {
                auto px = img.getPixelAt (x, y);
                if (px != bg) ++nonBg;
                // Orange range (the LookAndFeel gradients the button
                // colour, so the exact set colour rarely appears).
                if (px.getRed() > 200 && px.getGreen() > 80 && px.getGreen() < 180
                    && px.getBlue() < 80)
                    ++orange;
            }
        std::printf ("ui: %dx%d, non-background pixels %d, orange pixels %d\n",
                     img.getWidth(), img.getHeight(), nonBg, orange);
        check (nonBg > 1000, "ui: editor renders the button and labels");
        check (orange > 1000, "ui: the big Play button paints orange");
        juce::File out ("/home/hatch/workspace/phoneplay-check/test/proof-ui-v4.png");
        juce::PNGImageFormat png;
        if (auto stream = out.createOutputStream())
            png.writeImageToStream (img, *stream);
        std::printf ("ui: URL shown = %s\n", proc.getURL().toRawUTF8());
        std::printf ("failures: %d\n", failures);
        return failures == 0 ? 0 : 1;
    }

    int port = -1;
    for (int i = 0; i < 30 && (port < 8080 || port > 8090); ++i)
    {
        port = proc.getServerPort();
        if (port < 8080 || port > 8090)
            juce::Thread::sleep (100);
    }
    std::printf ("server: bound port = %d\n", port);
    check (port >= 8080 && port <= 8090, "server: bound a port in 8080-8090");
    juce::String url = proc.getURL();
    check (url.startsWith ("http://") && url.contains (":" + juce::String (port)),
           "server: URL shows the bound port");
    check (proc.getClientCount() == 0, "server: no clients at start");

    //--- mDNS: phoneplay.local resolves to the PC --------------------------
    {
        for (int i = 0; i < 20 && ! proc.isMdnsRunning(); ++i)
            juce::Thread::sleep (100);
        check (proc.isMdnsRunning(), "mdns: responder is running");
        // Packet logic, proven in-process (no socket): the response
        // builder turns a query packet into the right records.
        {
            auto q = mdnsBuildQueryPacket ("phoneplay.local", 1);
            std::vector<uint8_t> resp;
            check (mdnsBuildResponse (q.data(), (int) q.size(), proc.getLocalIPString(),
                                      proc.getServerPort(), resp),
                   "mdns: A query builds a response");
            std::string ip = mdnsFindARecord (resp.data(), (int) resp.size());
            std::printf ("mdns: A record for phoneplay.local = %s (want %s)\n",
                         ip.c_str(), proc.getLocalIPString().c_str());
            check (! ip.empty() && ip == proc.getLocalIPString(),
                   "mdns: A record holds the PC's LAN IP");
            auto qPtr = mdnsBuildQueryPacket ("_http._tcp.local", 12);
            std::vector<uint8_t> respPtr;
            check (mdnsBuildResponse (qPtr.data(), (int) qPtr.size(), proc.getLocalIPString(),
                                      proc.getServerPort(), respPtr),
                   "mdns: PTR query builds a response");
            std::string ptrStr ((const char*) respPtr.data(), respPtr.size());
            check (ptrStr.find ("PhonePlay") != std::string::npos,
                   "mdns: PTR reply names the PhonePlay service");
            std::vector<uint8_t> ann;
            mdnsBuildAnnouncement (proc.getLocalIPString(), proc.getServerPort(), ann);
            check (mdnsReadU16 (ann.data(), 6) == 4,
                   "mdns: announcement carries 4 records (PTR+SRV+TXT+A)");
        }
        // Wire test, best effort: this sandbox blocks all UDP sends
        // (EPERM), so a blocked send skips the wire check, it is not
        // a failure. On a real PC the query goes through.
        if (proc.isMdnsRunning())
        {
            std::vector<uint8_t> resp;
            int wire = mdnsQuery ("phoneplay.local", 1, resp);
            if (wire == 0)
            {
                std::printf ("mdns: UDP sends blocked in this sandbox — wire test skipped\n");
            }
            else
            {
                check (wire == 1, "mdns: A query over the wire gets a reply");
                if (wire == 1)
                    check (mdnsFindARecord (resp.data(), (int) resp.size())
                               == proc.getLocalIPString(),
                           "mdns: wire reply holds the PC's LAN IP");
            }
        }
    }

    //--- Audio: pass-through is bit-exact when not playing ------------------
    {
        juce::AudioBuffer<float> buf (2, kBlock);
        double phase = 0.0;
        fillSine (buf, phase);
        juce::AudioBuffer<float> copy (buf);
        juce::MidiBuffer midi;
        proc.processBlock (buf, midi);
        bool exact = true;
        for (int ch = 0; ch < 2 && exact; ++ch)
            for (int i = 0; i < kBlock; ++i)
                if (buf.getSample (ch, i) != copy.getSample (ch, i)) exact = false;
        check (exact, "audio: pass-through bit-exact when stopped");
        check (peakOf (buf) > 0.4f, "audio: pass-through carries the sine");
    }

    //--- HTTP: the phone page -------------------------------------------------
    {
        TestClient http;
        check (http.connectTo ("127.0.0.1", port), "http: connect to the server");
        check (http.writeAll ("GET / HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n"),
               "http: send GET /");
        juce::String page = http.readAll();
        check (page.contains ("200 OK"), "http: GET / returns 200");
        check (page.contains ("PhonePlay v4"), "http: page holds the PhonePlay v4 title");
        check (page.contains ("id=\"playBtn\""), "http: page holds the Play button");
        check (page.contains ("<audio"), "http: page keeps the audio element (MP3 fallback)");
        check (page.contains ("/stream.mp3"), "http: page points at the MP3 stream");
        check (page.contains ("/stream.pcm"), "http: page points at the PCM stream");
        check (page.contains ("AudioWorklet"), "http: page holds the worklet player");
        check (page.contains ("pcm-player"), "http: page names the worklet processor");
        check (! page.contains ("WebSocket"), "http: page holds no WebSocket client");
    }

    //--- Status: the phone page polls this --------------------------------
    {
        TestClient st;
        check (st.connectTo ("127.0.0.1", port), "status: connect to the server");
        check (st.writeAll ("GET /status HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n"),
               "status: send GET /status");
        juce::String resp = st.readAll();
        check (resp.contains ("200 OK"), "status: GET /status returns 200");
        check (resp.contains ("\"version\":\"v4\""), "status: body names v4");
        check (resp.contains ("\"playing\":false"), "status: body says stopped");
        // v3's harness checked for a "transport" field the status body
        // never had; the body carries playing/clients/port/rates.
        check (resp.contains ("\"encoderRate\""), "status: body carries the encoder rate");
    }

    //--- Play from the phone (plain HTTP, no WebSocket) --------------------
    {
        TestClient cmd;
        check (cmd.connectTo ("127.0.0.1", port), "cmd: connect to the server");
        check (cmd.writeAll ("GET /play HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n"),
               "cmd: send GET /play");
        juce::String resp = cmd.readAll();
        check (resp.contains ("200 OK"), "cmd: GET /play returns 200");
        check (waitForPlaying (proc, true), "cmd: play flips the plugin to playing");
    }

    //--- MP3 stream: headers, frames, real audio ---------------------------
    {
        TestClient mp3;
        check (mp3.connectTo ("127.0.0.1", port), "mp3: connect to the server");
        check (mp3.writeAll ("GET /stream.mp3 HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: keep-alive\r\n\r\n"),
               "mp3: send GET /stream.mp3");
        juce::String headers = mp3.readHttpHeaders (3000);
        check (headers.contains ("200 OK"), "mp3: stream returns 200");
        check (headers.contains ("audio/mpeg"), "mp3: content type is audio/mpeg");
        check (proc.getClientCount() == 1, "mp3: one phone client counted");

        // Drive ~1.4 s of sine through the plugin while the encoder runs,
        // then read the stream for up to 4 s.
        {
            juce::AudioBuffer<float> buf (2, kBlock);
            juce::MidiBuffer midi;
            double phase = 0.0;
            bool muted = true;
            for (int b = 0; b < 120; ++b)
            {
                fillSine (buf, phase);
                proc.processBlock (buf, midi);
                if (peakOf (buf) > 0.001f) muted = false;
            }
            check (muted, "audio: output silent while playing (PC muted)");
        }
        std::vector<uint8_t> bytes;
        mp3.readBytes (bytes, 4000);
        std::printf ("mp3: read %d bytes from the stream\n", (int) bytes.size());
        check (bytes.size() > 5000, "mp3: stream delivers bytes while playing");

        // Walk the MP3 frames: sync, MPEG-1 Layer III, 44100 Hz, 128 kbps.
        // Scan for the first frame start so a stray leading byte cannot
        // fail the walk.
        auto frameAt = [&] (size_t p, int& frameLen)
        {
            if (p + 4 > bytes.size()) return false;
            if (bytes[p] != 0xFF || (bytes[p + 1] & 0xE0) != 0xE0) return false;
            int version = (bytes[p + 1] >> 3) & 0x3;
            int layer = (bytes[p + 1] >> 1) & 0x3;
            int bitrateIdx = (bytes[p + 2] >> 4) & 0xF;
            int srIdx = (bytes[p + 2] >> 2) & 0x3;
            int padding = (bytes[p + 2] >> 1) & 0x1;
            if (version != 3 || layer != 1 || bitrateIdx != 9 || srIdx != 0) return false;
            frameLen = 144 * 128000 / 44100 + padding;
            return true;
        };
        size_t pos = 0;
        int firstLen = 0;
        while (pos + 4 <= bytes.size() && ! frameAt (pos, firstLen))
            ++pos;
        int frames = 0;
        while (pos + 4 <= bytes.size())
        {
            int frameLen = 0;
            if (! frameAt (pos, frameLen)) break;
            if (pos + (size_t) frameLen > bytes.size()) break;
            ++frames;
            pos += (size_t) frameLen;
        }
        std::printf ("mp3: %d valid frames parsed\n", frames);
        check (frames >= 10, "mp3: frames parse as MPEG-1 Layer III 44100 Hz 128 kbps");

        // Save the stream for the ffmpeg decode check (run after the test).
        juce::File out ("/tmp/phoneplay-stream.mp3");
        if (auto stream = out.createOutputStream())
            stream->write (bytes.data(), bytes.size());
        std::printf ("mp3: stream saved to /tmp/phoneplay-stream.mp3\n");
    }

    //--- PCM stream: headers, raw int16, real audio ------------------------
    {
        TestClient pcm;
        check (pcm.connectTo ("127.0.0.1", port), "pcm: connect to the server");
        check (pcm.writeAll ("GET /stream.pcm HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: keep-alive\r\n\r\n"),
               "pcm: send GET /stream.pcm");
        juce::String headers = pcm.readHttpHeaders (3000);
        check (headers.contains ("200 OK"), "pcm: stream returns 200");
        check (headers.contains ("audio/L16"), "pcm: content type is audio/L16");
        check (headers.contains ("rate=44100"), "pcm: header names the 44100 Hz rate");

        // Drive ~1.4 s more sine while the encoder runs, then read.
        {
            juce::AudioBuffer<float> buf (2, kBlock);
            juce::MidiBuffer midi;
            double phase = 0.0;
            for (int b = 0; b < 120; ++b)
            {
                fillSine (buf, phase);
                proc.processBlock (buf, midi);
            }
        }
        std::vector<uint8_t> bytes;
        pcm.readBytes (bytes, 4000);
        std::printf ("pcm: read %d bytes from the stream\n", (int) bytes.size());
        check (bytes.size() > 5000, "pcm: stream delivers bytes while playing");

        // Decode the whole stereo frames: a 0.5-amplitude 440 Hz sine
        // has RMS near 0.5/sqrt(2) * 32767 and peak near 0.5 * 32767.
        size_t frames = bytes.size() / 4;
        double sumSq = 0.0;
        int peak = 0;
        for (size_t f = 0; f < frames; ++f)
        {
            for (int ch = 0; ch < 2; ++ch)
            {
                size_t off = f * 4 + (size_t) ch * 2;
                int16_t v = (int16_t) ((uint16_t) bytes[off]
                                       | ((uint16_t) bytes[off + 1] << 8));
                sumSq += (double) v * (double) v;
                peak = juce::jmax (peak, std::abs ((int) v));
            }
        }
        double rms = (frames > 0) ? std::sqrt (sumSq / (double) (frames * 2)) : 0.0;
        std::printf ("pcm: %d frames, RMS %.0f, peak %d\n", (int) frames, rms, peak);
        check (frames > 1000, "pcm: stream carries whole stereo frames");
        check (rms > 8000.0 && rms < 15000.0, "pcm: RMS matches the 0.5 sine");
        check (peak > 12000 && peak <= 32767, "pcm: peak matches the 0.5 sine");

        // Save the stream for a listen check (run after the test).
        juce::File out ("/tmp/phoneplay-stream.pcm");
        if (auto stream = out.createOutputStream())
            stream->write (bytes.data(), bytes.size());
        std::printf ("pcm: stream saved to /tmp/phoneplay-stream.pcm\n");
    }

    //--- Queue caps: drop-oldest, proven in-process -----------------------
    // A ClientConnection over a real accepted socket, thread never
    // started: pushMp3Chunk/pushPcmChunk only touch the queues, so
    // the cap logic is exact and timing-free.
    {
        juce::StreamingSocket listener;
        check (listener.createListener (0), "cap: listener binds an ephemeral port");
        int ephPort = listener.getBoundPort();
        check (ephPort > 0, "cap: ephemeral port is valid");
        juce::StreamingSocket dialer;
        check (dialer.connect ("127.0.0.1", ephPort, 3000), "cap: dialer connects");
        std::unique_ptr<juce::StreamingSocket> accepted (listener.waitForNextConnection());
        check (accepted != nullptr, "cap: listener accepts the dialer");
        PhonePlayProcessor::ClientConnection conn (proc, std::move (accepted));
        auto markerChunk = [] (int index, size_t numBytes)
        {
            auto c = std::make_shared<std::vector<uint8_t>> (numBytes, 0);
            (*c)[0] = (uint8_t) (index & 0xFF);
            (*c)[1] = (uint8_t) ((index >> 8) & 0xFF);
            return c;
        };
        auto frontMarker = [] (const std::shared_ptr<std::vector<uint8_t>>& c)
        {
            if (c == nullptr || c->size() < 2) return -1;
            return (int) (*c)[0] | ((int) (*c)[1] << 8);
        };
        // PCM: 40 chunks x 4608 bytes = 184320 pushed, cap 131072.
        // 4608 * 28 = 129024 stays, so chunks 12..39 remain.
        for (int i = 0; i < 40; ++i)
            conn.pushPcmChunk (markerChunk (i, 4608));
        std::printf ("cap: PCM queue bytes %d, front marker %d\n",
                     conn.getPcmQueueBytes(), frontMarker (conn.peekPcmQueueFront()));
        check (conn.getPcmQueueBytes() == 129024, "cap: PCM queue holds at most 128 KB");
        check (frontMarker (conn.peekPcmQueueFront()) == 12,
               "cap: PCM queue dropped the oldest chunks first");
        // MP3: 100 chunks x 417 bytes = 41700 pushed, cap 32768.
        // 417 * 78 = 32526 stays, so chunks 22..99 remain.
        for (int i = 0; i < 100; ++i)
            conn.pushMp3Chunk (markerChunk (i, 417));
        std::printf ("cap: MP3 queue bytes %d, front marker %d\n",
                     conn.getMp3QueueBytes(), frontMarker (conn.peekMp3QueueFront()));
        check (conn.getMp3QueueBytes() == 32526, "cap: MP3 queue holds at most 32 KB");
        check (frontMarker (conn.peekMp3QueueFront()) == 22,
               "cap: MP3 queue dropped the oldest chunks first");
        conn.closeSocket();
    }

    //--- Stop from the phone ------------------------------------------------
    {
        TestClient cmd;
        check (cmd.connectTo ("127.0.0.1", port), "cmd: connect to the server");
        check (cmd.writeAll ("GET /stop HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n"),
               "cmd: send GET /stop");
        juce::String resp = cmd.readAll();
        check (resp.contains ("200 OK"), "cmd: GET /stop returns 200");
        check (waitForPlaying (proc, false), "cmd: stop flips the plugin to stopped");
    }

    // Pass-through again after stop.
    {
        juce::AudioBuffer<float> buf (2, kBlock);
        double phase = 0.0;
        fillSine (buf, phase);
        juce::AudioBuffer<float> copy (buf);
        juce::MidiBuffer midi;
        proc.processBlock (buf, midi);
        bool exact = true;
        for (int ch = 0; ch < 2 && exact; ++ch)
            for (int i = 0; i < kBlock; ++i)
                if (buf.getSample (ch, i) != copy.getSample (ch, i)) exact = false;
        check (exact, "audio: pass-through bit-exact again after stop");
    }

    std::printf ("failures: %d\n", failures);
    return failures == 0 ? 0 : 1;
}
