// PhonePlay v3 by j5002 — VST3 effect, Windows 64-bit.
// One big Play/Stop button, last on the Studio One master/main bus.
// The plugin runs a small web server on the local network (port 8080).
// Open the shown URL on a phone (same Wi-Fi, no app install) and the
// phone page plays the mix and has its own Play/Stop button.
// Reaching the page is trivial: scan the QR code in the plugin UI
// (zero typing), or type http://phoneplay.local (mDNS), or use the
// raw IP URL shown under the QR code.
// Play: start the Studio One transport (spacebar, see below), mute the
// plugin output (PC speakers go silent) and stream the stereo mix to
// the phone as plain MP3 over HTTP (/stream.mp3). The phone plays it
// with a normal <audio> element — no WebSocket, no PCM queue, no
// AudioWorklet. Stop: stop streaming, unmute the plugin output and
// stop the transport (spacebar again).
// The MP3 encoder is Shine 3.1.1 (fixed-point, vendored in shine/),
// running at 44.1 or 48 kHz, 128 kbps stereo. The host may run at
// 44.1/48/88.2/96/176.4/192 kHz (or 32 kHz): integer decimation by
// averaging covers the common rates, anything else falls back to a
// linear resample to 44.1 kHz.
// Limits (by design): same Wi-Fi network only; the stream takes a
// few seconds to start on the phone (buffering — fine for listening
// to a mix, not for live playing or recording); the spacebar trick
// needs Studio One as the foreground window.
// VST3 has no host transport API, so transport control simulates the
// spacebar keypress on Windows (SendInput VK_SPACE) after bringing the
// Studio One window to the foreground. The plugin only sends the
// spacebar when the cached host transport state says it is needed
// (Play while stopped, Stop while playing), so it does not toggle the
// transport the wrong way when Studio One already plays.
// Winsock first: windows.h pulls in the old winsock.h (v1) unless
// winsock2.h is already included, and ws2tcpip.h needs the winsock2
// types (ip_mreq, inet_ntop, IP_MSFILTER). JUCE also includes
// windows.h, so these must come before the JUCE headers too.
#ifdef _WIN32
 #ifndef WIN32_LEAN_AND_MEAN
  #define WIN32_LEAN_AND_MEAN
 #endif
 #include <winsock2.h>
 #include <ws2tcpip.h>
 #include <windows.h>
#endif

#include <juce_audio_processors/juce_audio_processors.h>
#include <juce_audio_utils/juce_audio_utils.h>
#include <juce_gui_basics/juce_gui_basics.h>
#include "qrcodegen.hpp"
// Shine 3.1.1 has no extern "C" guards in its headers, so the include
// must be wrapped (the encoder itself is plain C).
extern "C" {
#include "shine/layer3.h"
}

#ifdef _WIN32
 #include <string>
 #include <algorithm>
#else
 #include <sys/socket.h>
 #include <sys/types.h>
 #include <netinet/in.h>
 #include <arpa/inet.h>
 #include <unistd.h>
 #include <cstring>
 #include <csignal>
#endif

//==============================================================================
namespace
{
    // The LAN IP of this PC, for the URL shown in the plugin UI. Uses a
    // UDP socket "connected" to a public IP (no packet is ever sent) and
    // reads back the local address. Falls back to 127.0.0.1.
    juce::String getLocalIPAddress()
    {
    #ifdef _WIN32
        WSADATA wsa;
        if (WSAStartup (MAKEWORD (2, 2), &wsa) != 0) return "127.0.0.1";
        SOCKET s = socket (AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (s == INVALID_SOCKET) { WSACleanup(); return "127.0.0.1"; }
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons (80);
        addr.sin_addr.s_addr = inet_addr ("8.8.8.8");
        juce::String ip = "127.0.0.1";
        if (connect (s, (sockaddr*) &addr, sizeof (addr)) == 0)
        {
            sockaddr_in local{};
            int len = sizeof (local);
            if (getsockname (s, (sockaddr*) &local, &len) == 0)
            {
                char buf[64] = {};
                if (inet_ntop (AF_INET, &local.sin_addr, buf, sizeof (buf)) != nullptr)
                    ip = buf;
            }
        }
        closesocket (s);
        WSACleanup();
        return ip;
    #else
        int s = socket (AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (s < 0) return "127.0.0.1";
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons (80);
        addr.sin_addr.s_addr = inet_addr ("8.8.8.8");
        juce::String ip = "127.0.0.1";
        if (connect (s, (sockaddr*) &addr, sizeof (addr)) == 0)
        {
            sockaddr_in local{};
            socklen_t len = sizeof (local);
            if (getsockname (s, (sockaddr*) &local, &len) == 0)
            {
                char buf[64] = {};
                if (inet_ntop (AF_INET, &local.sin_addr, buf, sizeof (buf)) != nullptr)
                    ip = buf;
            }
        }
        ::close (s);
        return ip;
    #endif
    }

    // Render a QR code for the given text into a square image (white
    // background, black modules, 4-module quiet zone). Empty image if
    // the text cannot be encoded.
    juce::Image renderQrCode (const juce::String& text, int pixels)
    {
        // QrCode has no default constructor, so build it in place.
        std::unique_ptr<qrcodegen::QrCode> qr;
        try
        {
            qr = std::make_unique<qrcodegen::QrCode> (
                qrcodegen::QrCode::encodeText (text.toRawUTF8(), qrcodegen::QrCode::Ecc::MEDIUM));
        }
        catch (...) { return {}; }
        const int border = 4;
        int total = qr->getSize() + border * 2;
        juce::Image img (juce::Image::RGB, pixels, pixels, true);
        juce::Graphics g (img);
        g.fillAll (juce::Colours::white);
        g.setColour (juce::Colours::black);
        float scale = (float) pixels / (float) total;
        for (int y = 0; y < qr->getSize(); ++y)
            for (int x = 0; x < qr->getSize(); ++x)
                if (qr->getModule (x, y))
                    g.fillRect ((x + border) * scale, (y + border) * scale, scale + 0.5f, scale + 0.5f);
        return img;
    }
}

//==============================================================================
// Minimal mDNS responder (RFC 6762). The plugin announces the name
// "phoneplay.local" so a phone can open http://phoneplay.local
// instead of typing the IP. It answers A queries for phoneplay.local
// and PTR/SRV/TXT queries for the _http._tcp service, and sends
// unsolicited announcements so caches pick the name up. If UDP 5353
// is already held (e.g. by Bonjour), the bind fails and mDNS stays
// off — the QR code and the raw IP URL still work. Query responses
// go back unicast to the querier; announcements go multicast.
namespace
{
    constexpr uint16_t kMdnsPort = 5353;
    const char* kMdnsName = "phoneplay.local";
    const char* kMdnsService = "PhonePlay._http._tcp.local";
    const char* kMdnsServiceType = "_http._tcp.local";

    void mdnsAppendU16 (std::vector<uint8_t>& buf, uint16_t v)
    {
        buf.push_back ((uint8_t) (v >> 8));
        buf.push_back ((uint8_t) v);
    }

    void mdnsAppendU32 (std::vector<uint8_t>& buf, uint32_t v)
    {
        buf.push_back ((uint8_t) (v >> 24));
        buf.push_back ((uint8_t) (v >> 16));
        buf.push_back ((uint8_t) (v >> 8));
        buf.push_back ((uint8_t) v);
    }

    // Encode a dotted name as DNS labels (no compression).
    void mdnsAppendName (std::vector<uint8_t>& buf, const std::string& name)
    {
        size_t start = 0;
        for (;;)
        {
            size_t dot = name.find ('.', start);
            std::string label = (dot == std::string::npos)
                ? name.substr (start) : name.substr (start, dot - start);
            buf.push_back ((uint8_t) label.size());
            buf.insert (buf.end(), label.begin(), label.end());
            if (dot == std::string::npos) break;
            start = dot + 1;
        }
        buf.push_back (0);
    }

    // Read a DNS name from a packet (handles compression pointers).
    // False if the name runs past the end of the packet.
    bool mdnsReadName (const uint8_t* data, int len, int& offset, std::string& out)
    {
        out.clear();
        int pos = offset;
        int jumps = 0;
        int endPos = -1;
        while (pos < len)
        {
            uint8_t b = data[pos];
            if (b == 0)
            {
                offset = (endPos >= 0) ? endPos : pos + 1;
                return true;
            }
            if ((b & 0xC0) == 0xC0)
            {
                if (pos + 1 >= len || ++jumps > 8) return false;
                if (endPos < 0) endPos = pos + 2;
                pos = ((b & 0x3F) << 8) | data[pos + 1];
                continue;
            }
            int labelLen = b;
            if (pos + 1 + labelLen > len) return false;
            if (! out.empty()) out += '.';
            out.append ((const char*) data + pos + 1, (size_t) labelLen);
            pos += 1 + labelLen;
        }
        return false;
    }

    uint16_t mdnsReadU16 (const uint8_t* data, int offset)
    {
        return (uint16_t) (((uint16_t) data[offset] << 8) | data[offset + 1]);
    }

    std::string mdnsLower (std::string s)
    {
        for (auto& c : s) c = (char) std::tolower ((unsigned char) c);
        return s;
    }

    void mdnsAppendARecord (std::vector<uint8_t>& buf, const std::string& ip)
    {
        mdnsAppendName (buf, kMdnsName);
        mdnsAppendU16 (buf, 1);      // TYPE A
        mdnsAppendU16 (buf, 0x8001); // CLASS IN + cache-flush
        mdnsAppendU32 (buf, 120);    // TTL seconds
        mdnsAppendU16 (buf, 4);
        in_addr addr{};
        addr.s_addr = inet_addr (ip.c_str());
        const uint8_t* bytes = (const uint8_t*) &addr.s_addr;
        buf.insert (buf.end(), bytes, bytes + 4);
    }

    void mdnsAppendPtrRecord (std::vector<uint8_t>& buf)
    {
        mdnsAppendName (buf, kMdnsServiceType);
        mdnsAppendU16 (buf, 12); // TYPE PTR
        mdnsAppendU16 (buf, 1);  // CLASS IN
        mdnsAppendU32 (buf, 4500);
        std::vector<uint8_t> rdata;
        mdnsAppendName (rdata, kMdnsService);
        mdnsAppendU16 (buf, (uint16_t) rdata.size());
        buf.insert (buf.end(), rdata.begin(), rdata.end());
    }

    void mdnsAppendSrvRecord (std::vector<uint8_t>& buf, int port)
    {
        mdnsAppendName (buf, kMdnsService);
        mdnsAppendU16 (buf, 33);     // TYPE SRV
        mdnsAppendU16 (buf, 0x8001); // CLASS IN + cache-flush
        mdnsAppendU32 (buf, 120);
        std::vector<uint8_t> rdata;
        mdnsAppendU16 (rdata, 0); // priority
        mdnsAppendU16 (rdata, 0); // weight
        mdnsAppendU16 (rdata, (uint16_t) port);
        mdnsAppendName (rdata, kMdnsName);
        mdnsAppendU16 (buf, (uint16_t) rdata.size());
        buf.insert (buf.end(), rdata.begin(), rdata.end());
    }

    void mdnsAppendTxtRecord (std::vector<uint8_t>& buf)
    {
        mdnsAppendName (buf, kMdnsService);
        mdnsAppendU16 (buf, 16);     // TYPE TXT
        mdnsAppendU16 (buf, 0x8001); // CLASS IN + cache-flush
        mdnsAppendU32 (buf, 4500);
        const char* txt = "path=/";
        size_t txtLen = std::strlen (txt);
        mdnsAppendU16 (buf, (uint16_t) (1 + txtLen));
        buf.push_back ((uint8_t) txtLen);
        buf.insert (buf.end(), txt, txt + txtLen);
    }

    // Parse the questions of a query packet and build a response with
    // every matching record (all in the answer section). False when
    // nothing matches or the packet is not a query.
    bool mdnsBuildResponse (const uint8_t* data, int len, const std::string& ip,
                            int port, std::vector<uint8_t>& out)
    {
        if (len < 12) return false;
        if ((mdnsReadU16 (data, 2) & 0x8000) != 0) return false; // a response
        uint16_t qd = mdnsReadU16 (data, 4);
        if (qd == 0) return false;
        int offset = 12;
        std::vector<uint8_t> records;
        int count = 0;
        for (int i = 0; i < qd; ++i)
        {
            std::string name;
            if (! mdnsReadName (data, len, offset, name)) return false;
            if (offset + 4 > len) return false;
            uint16_t qtype = mdnsReadU16 (data, offset);
            uint16_t qclass = mdnsReadU16 (data, offset + 2) & 0x7FFF;
            offset += 4;
            if (qclass != 1) continue;
            std::string lower = mdnsLower (name);
            if (lower == kMdnsName && (qtype == 1 || qtype == 255))
            {
                mdnsAppendARecord (records, ip); ++count;
            }
            else if (lower == kMdnsServiceType && (qtype == 12 || qtype == 255))
            {
                mdnsAppendPtrRecord (records); ++count;
                mdnsAppendSrvRecord (records, port); ++count;
                mdnsAppendTxtRecord (records); ++count;
                mdnsAppendARecord (records, ip); ++count;
            }
            else if (lower == mdnsLower (kMdnsService)
                     && (qtype == 33 || qtype == 16 || qtype == 255))
            {
                if (qtype == 33 || qtype == 255) { mdnsAppendSrvRecord (records, port); ++count; }
                if (qtype == 16 || qtype == 255) { mdnsAppendTxtRecord (records); ++count; }
                if (qtype == 255) { mdnsAppendARecord (records, ip); ++count; }
            }
        }
        if (count == 0) return false;
        out.clear();
        mdnsAppendU16 (out, 0);      // ID (0 for mDNS)
        mdnsAppendU16 (out, 0x8400); // flags: response, authoritative
        mdnsAppendU16 (out, 0);      // QDCOUNT
        mdnsAppendU16 (out, (uint16_t) count);
        mdnsAppendU16 (out, 0);      // NSCOUNT
        mdnsAppendU16 (out, 0);      // ARCOUNT
        out.insert (out.end(), records.begin(), records.end());
        return true;
    }

    // Unsolicited announcement: the service records, sent multicast so
    // caches on the network pick the name up.
    void mdnsBuildAnnouncement (const std::string& ip, int port, std::vector<uint8_t>& out)
    {
        std::vector<uint8_t> records;
        mdnsAppendPtrRecord (records);
        mdnsAppendSrvRecord (records, port);
        mdnsAppendTxtRecord (records);
        mdnsAppendARecord (records, ip);
        out.clear();
        mdnsAppendU16 (out, 0);
        mdnsAppendU16 (out, 0x8400);
        mdnsAppendU16 (out, 0);
        mdnsAppendU16 (out, 4);
        mdnsAppendU16 (out, 0);
        mdnsAppendU16 (out, 0);
        out.insert (out.end(), records.begin(), records.end());
    }
}

//==============================================================================
// The phone page. One file, no app install: open the URL, tap Play.
// Audio comes as plain MP3 over HTTP (/stream.mp3) and plays in a
// normal <audio> element — the path every phone browser already
// knows, with a few seconds of buffering on load. Play/Stop and the
// status go over tiny HTTP calls (/play, /stop, /status).
namespace
{
    const char* kPhonePage = R"HTML(<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1, maximum-scale=1, user-scalable=no">
<title>PhonePlay v3</title>
<style>
  body { margin: 0; background: #111; color: #eee; font-family: sans-serif; text-align: center; }
  h1 { font-size: 28px; margin: 28px 0 4px; }
  #version { font-size: 14px; color: #777; margin: 0 0 8px; }
  #status { font-size: 16px; color: #aaa; margin: 8px 0 24px; min-height: 22px; }
  #playBtn { width: 220px; height: 220px; border-radius: 50%; border: none;
             background: #ff7a1a; color: #fff; font-size: 34px; font-weight: bold; }
  #playBtn.stop { background: #c0392b; }
  #stream { font-size: 14px; color: #777; margin-top: 24px; }
</style>
</head>
<body>
<h1>PhonePlay</h1>
<div id="version">v3</div>
<div id="status">Connecting...</div>
<button id="playBtn">Play</button>
<div id="stream"></div>
<audio id="player" preload="none"></audio>
<script>
var player = document.getElementById('player');
var statusEl = document.getElementById('status');
var streamEl = document.getElementById('stream');
var btn = document.getElementById('playBtn');
var playing = false;
var fadeTimer = null;

function setStatus (t) { statusEl.textContent = t; }

function fadeTo (target, ms) {
  if (fadeTimer) { clearInterval(fadeTimer); fadeTimer = null; }
  var start = player.volume;
  var t0 = Date.now();
  fadeTimer = setInterval(function () {
    var k = Math.min(1, (Date.now() - t0) / ms);
    player.volume = start + (target - start) * k;
    if (k >= 1) { clearInterval(fadeTimer); fadeTimer = null; }
  }, 30);
}

function setPlaying (p) {
  playing = p;
  btn.textContent = p ? 'Stop' : 'Play';
  btn.classList.toggle('stop', p);
}

function cmd (path) {
  fetch(path, { cache: 'no-store' }).catch(function () {});
}

btn.onclick = function () {
  if (!playing) {
    // Start the audio element inside the tap (iOS needs the gesture),
    // then tell the plugin to start the transport and the stream.
    player.src = '/stream.mp3';
    player.volume = 0;
    var p = player.play();
    if (p && p.catch) p.catch(function () {
      setStatus('Tap Play again - the browser blocked audio');
    });
    fadeTo(1, 300);
    setPlaying(true);
    setStatus('Streaming');
    cmd('/play');
  } else {
    cmd('/stop');
    fadeTo(0, 150);
    setTimeout(function () {
      player.pause();
      player.removeAttribute('src');
      player.load();
    }, 200);
    setPlaying(false);
    setStatus('Stopped');
  }
};

player.addEventListener('error', function () {
  if (playing) setStatus('Stream lost - tap Play to retry');
});

function poll () {
  fetch('/status', { cache: 'no-store' })
    .then(function (r) { return r.json(); })
    .then(function (m) {
      if (m.playing !== playing) setPlaying(m.playing);
      streamEl.textContent = 'MP3 ' + (m.encoderRate || 44100) + ' Hz stereo';
      var s = m.playing ? 'Streaming - transport ' + m.transport
                        : 'Stopped - transport ' + m.transport;
      if (m.note) s += ' - ' + m.note;
      setStatus(s);
    })
    .catch(function () { setStatus('No connection to the plugin'); });
}
setInterval(poll, 2000);
poll();
</script>
</body>
</html>
)HTML";
}

//==============================================================================
// __TRANSPORT_NAMESPACE__

//==============================================================================
class PhonePlayProcessor : public juce::AudioProcessor
{
public:
    PhonePlayProcessor();
    ~PhonePlayProcessor() override;

    //--- AudioProcessor -------------------------------------------------------
    const juce::String getName() const override { return "PhonePlay v3"; }
    bool acceptsMidi() const override { return false; }
    bool producesMidi() const override { return false; }
    bool isMidiEffect() const override { return false; }
    double getTailLengthSeconds() const override { return 0.0; }
    int getNumPrograms() override { return 1; }
    int getCurrentProgram() override { return 0; }
    void setCurrentProgram (int) override {}
    const juce::String getProgramName (int) override { return {}; }
    void changeProgramName (int, const juce::String&) override {}
    bool hasEditor() const override { return true; }
    juce::AudioProcessorEditor* createEditor() override;

    void prepareToPlay (double sampleRate, int) override
    {
        currentSampleRate = (float) sampleRate;
        // Pick the MP3 encoder rate from the host rate. Shine encodes
        // MPEG-I rates (32/44.1/48 kHz); integer decimation by
        // averaging covers 88.2/96/176.4/192 kHz. Anything else falls
        // back to a linear resample to 44.1 kHz.
        double sr = sampleRate;
        if (sr == 44100.0 || sr == 88200.0 || sr == 176400.0)
        {
            encoderRate = 44100; decimation = (int) (sr / 44100.0); useLinearResample = false;
        }
        else if (sr == 48000.0 || sr == 96000.0 || sr == 192000.0)
        {
            encoderRate = 48000; decimation = (int) (sr / 48000.0); useLinearResample = false;
        }
        else if (sr == 32000.0)
        {
            encoderRate = 32000; decimation = 1; useLinearResample = false;
        }
        else
        {
            encoderRate = 44100; decimation = 1; useLinearResample = true;
            resampleStep = sr / 44100.0;
        }
        resetFeedState();
        fifo.reset();
    }

    void releaseResources() override {}

    bool isBusesLayoutSupported (const BusesLayout& layouts) const override
    {
        if (layouts.getMainOutputChannelSet() != juce::AudioChannelSet::mono()
            && layouts.getMainOutputChannelSet() != juce::AudioChannelSet::stereo())
            return false;
        return true;
    }

    void processBlock (juce::AudioBuffer<float>& buffer, juce::MidiBuffer&) override
    {
        juce::ScopedNoDenormals noDenormals;

        // Cache the host transport state from the playhead, so the
        // spacebar only fires when it is actually needed.
        if (auto* ph = getPlayHead())
        {
            if (auto pos = ph->getPosition())
            {
                hasPlayheadState.store (true);
                hostPlayingCached.store (pos->getIsPlaying());
            }
        }

        if (playing.load())
        {
            // Feed the MP3 encoder queue, then mute the output
            // (PC speakers go silent).
            feedBuffer (buffer);
            buffer.clear();
        }
        // Not playing: do nothing — the input passes through untouched.
    }

    void getStateInformation (juce::MemoryBlock&) override {}
    void setStateInformation (const void*, int) override {}

    //--- PhonePlay ------------------------------------------------------------
    // Thread-safe: the editor button and the phone commands both call
    // this. Flips the playing state and drives the Studio One transport.
    // The FIFO/feed reset only runs when turning on (no audio thread
    // writes while stopped, so the reset cannot race a write).
    void setPlaying (bool shouldPlay)
    {
        if (playing.load() == shouldPlay) return;
        playing.store (shouldPlay);
        if (shouldPlay)
        {
            fifo.reset();
            resetFeedState();
        }
        triggerTransport (shouldPlay);
    }

    bool isPlaying() const { return playing.load(); }
    int getServerPort() const { return serverPort.load(); }
    juce::String getURL() const
    {
        int port = serverPort.load();
        if (port <= 0) return "Server not running";
        return "http://" + getLocalIP() + ":" + juce::String (port);
    }
    // Short typed fallback (mDNS). Only useful when the mDNS
    // responder is running; the QR code always holds the IP URL.
    juce::String getMdnsUrl() const { return "http://phoneplay.local"; }
    bool isMdnsRunning() const; // defined after MdnsThread (incomplete type here)
    std::string getLocalIPString() const { return getLocalIP().toStdString(); }
    int getClientCount() const { return clientCount.load(); }
    juce::String getTransportNote() const { return transportNote; }
    float getCurrentSampleRate() const { return currentSampleRate; }
    int getEncoderRate() const { return encoderRate; }

    // Transport state as read from the playhead: "playing", "stopped"
    // or "unknown" (no playhead seen yet).
    juce::String getTransportState() const
    {
        if (! hasPlayheadState.load()) return "unknown";
        return hostPlayingCached.load() ? "playing" : "stopped";
    }

    // Status for the phone page (/status) and the editor.
    juce::String statusJson() const
    {
        juce::String s = "{\"version\":\"v3\",\"playing\":";
        s += isPlaying() ? "true" : "false";
        s += ",\"clients\":" + juce::String (clientCount.load());
        s += ",\"serverPort\":" + juce::String (serverPort.load());
        s += ",\"transport\":\"" + getTransportState() + "\"";
        s += ",\"sampleRate\":" + juce::String ((int) currentSampleRate);
        s += ",\"encoderRate\":" + juce::String (encoderRate);
        s += ",\"note\":\"";
        s += transportNote.replace ("\"", "'").replace ("\\", "/").replace ("\n", " ");
        s += "\"}";
        return s;
    }

    // Re-read the LAN IP (the PC can get a new DHCP lease mid-session).
    // The editor calls this every few seconds; the URL and QR follow.
    void refreshNetwork()
    {
        juce::String fresh = getLocalIPAddress();
        juce::ScopedLock lock (ipLock);
        localIP = fresh;
    }

private:
    static constexpr int kFifoCapacitySamples = 768000; // 2 s stereo int16 at 192 kHz
    static constexpr int kMp3FrameSamples = 1152;       // per channel per encoder pass (MPEG-I)
    static constexpr int kMp3ChunkSamples = kMp3FrameSamples * 2; // interleaved int16

    std::atomic<bool> playing { false };
    std::atomic<bool> hasPlayheadState { false };
    std::atomic<bool> hostPlayingCached { false };
    std::atomic<int> serverPort { -1 };
    std::atomic<int> clientCount { 0 };
    juce::String localIP;
    mutable juce::CriticalSection ipLock;
    juce::String transportNote;
    float currentSampleRate = 44100.0f;

    // Encoder feed: the host rate is converted to the encoder rate
    // (44.1 or 48 kHz) before the samples reach the FIFO.
    int encoderRate = 44100;
    int decimation = 1;
    bool useLinearResample = false;
    double resampleStep = 1.0;   // input samples per output sample
    double resamplePhase = 0.0;
    float resamplePrevL = 0.0f, resamplePrevR = 0.0f;
    bool resampleHasPrev = false;
    int decimCount = 0;
    float decimAccL = 0.0f, decimAccR = 0.0f;

    juce::String getLocalIP() const
    {
        juce::ScopedLock lock (ipLock);
        return localIP;
    }

    juce::AbstractFifo fifo;
    std::vector<int16_t> fifoBuffer;

    void resetFeedState()
    {
        resamplePhase = 0.0;
        resamplePrevL = resamplePrevR = 0.0f;
        resampleHasPrev = false;
        decimCount = 0;
        decimAccL = decimAccR = 0.0f;
    }

    void emitPcmFrame (float l, float r)
    {
        int16_t pair[2] = { (int16_t) (juce::jlimit (-1.0f, 1.0f, l) * 32767.0f),
                            (int16_t) (juce::jlimit (-1.0f, 1.0f, r) * 32767.0f) };
        pushPcm (pair, 2);
    }

    // Pushes int16 samples into the FIFO, dropping them if the FIFO is
    // full (the encoder just starves briefly; the phone skips ahead).
    void pushPcm (const int16_t* data, int numSamples)
    {
        int offset = 0;
        while (offset < numSamples)
        {
            int start1 = 0, size1 = 0, start2 = 0, size2 = 0;
            fifo.prepareToWrite (numSamples - offset, start1, size1, start2, size2);
            int total = size1 + size2;
            if (total <= 0) return;
            for (int i = 0; i < size1; ++i) fifoBuffer[(size_t) (start1 + i)] = data[offset + i];
            for (int i = 0; i < size2; ++i) fifoBuffer[(size_t) (start2 + i)] = data[offset + size1 + i];
            fifo.finishedWrite (total);
            offset += total;
        }
    }

    // Converts one audio block to int16 at the encoder rate and feeds
    // the FIFO: passthrough at 44.1/48/32 kHz, average-decimation at
    // 88.2/96/176.4/192 kHz, linear resample anywhere else.
    void feedBuffer (const juce::AudioBuffer<float>& buffer)
    {
        int numSamples = buffer.getNumSamples();
        int numCh = buffer.getNumChannels();
        for (int i = 0; i < numSamples; ++i)
        {
            float l = buffer.getSample (0, i);
            float r = (numCh > 1) ? buffer.getSample (1, i) : l;
            if (useLinearResample)
            {
                if (! resampleHasPrev)
                {
                    resamplePrevL = l; resamplePrevR = r; resampleHasPrev = true;
                }
                while (resamplePhase < 1.0)
                {
                    float f = (float) resamplePhase;
                    emitPcmFrame (resamplePrevL + (l - resamplePrevL) * f,
                                  resamplePrevR + (r - resamplePrevR) * f);
                    resamplePhase += resampleStep;
                }
                resamplePhase -= 1.0;
                resamplePrevL = l; resamplePrevR = r;
            }
            else if (decimation == 1)
            {
                emitPcmFrame (l, r);
            }
            else
            {
                decimAccL += l; decimAccR += r;
                if (++decimCount >= decimation)
                {
                    emitPcmFrame (decimAccL / (float) decimation,
                                  decimAccR / (float) decimation);
                    decimAccL = decimAccR = 0.0f; decimCount = 0;
                }
            }
        }
    }

    void triggerTransport (bool wantPlaying)
    {
    #ifdef _WIN32
        // Only send the spacebar when the cached host state says it is
        // needed. If no playhead was ever seen, send it blindly.
        if (hasPlayheadState.load() && hostPlayingCached.load() == wantPlaying)
            return;
        if (sendSpacebarToStudioOne())
            transportNote.clear();
        else
            transportNote = "Studio One window not found - press play in Studio One";
    #else
        (void) wantPlaying;
    #endif
    }

    // Called from a client connection thread. setPlaying is thread-safe,
    // so the command applies at once (no message-thread hop needed).
    void onPhoneCommand (const juce::String& cmd)
    {
        if (cmd != "play" && cmd != "stop") return;
        setPlaying (cmd == "play");
    }

    void broadcastMp3 (const uint8_t* data, int numBytes);

    //--- Server ---------------------------------------------------------------
    struct ClientConnection;
    struct ServerThread;
    struct MdnsThread;
    std::unique_ptr<ServerThread> server;
    std::unique_ptr<MdnsThread> mdns;

    friend struct ClientConnection;
    friend struct ServerThread;
    friend struct MdnsThread;
};

//==============================================================================
// One phone connection. Serves the phone page (/), the MP3 stream
// (/stream.mp3), the play/stop commands (/play, /stop) and the status
// (/status) over plain HTTP. No WebSocket anywhere: the stream is a
// normal progressive MP3 download that the phone plays with an
// <audio> element.
//
// The stream thread can block inside send() when a phone stops
// reading, so socket writes deliberately take no lock: closeSocket()
// (called from the server shutdown) must be able to close the socket
// without waiting on a lock held by a blocked send. A concurrent
// close just makes the send fail, which ends the stream loop. A
// 5-second send timeout bounds the worst case.
struct PhonePlayProcessor::ClientConnection : juce::Thread
{
    ClientConnection (PhonePlayProcessor& p, std::unique_ptr<juce::StreamingSocket> s)
        : Thread ("PhonePlayClient"), owner (p), socket (std::move (s)) {}

    void run() override
    {
        juce::String path;
        if (! readHttpRequest (path))
        {
            closeSocket();
            return;
        }
        if (path == "/stream.mp3")
        {
            if (! sendStreamHeaders()) { closeSocket(); return; }
            setSendTimeout();
            isStream = true;
            owner.clientCount.fetch_add (1);
            runStreamLoop();
            owner.clientCount.fetch_sub (1);
        }
        else if (path == "/play" || path == "/stop")
        {
            owner.onPhoneCommand (path == "/play" ? "play" : "stop");
            sendJson (owner.statusJson());
        }
        else if (path == "/status")
        {
            sendJson (owner.statusJson());
        }
        else if (path == "/" || path.isEmpty())
        {
            juce::String page = kPhonePage;
            juce::String header = "HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=utf-8\r\nContent-Length: "
                + juce::String ((int) page.getNumBytesAsUTF8()) + "\r\nConnection: close\r\n\r\n";
            writeAll (header.toRawUTF8(), (int) header.getNumBytesAsUTF8());
            writeAll (page.toRawUTF8(), (int) page.getNumBytesAsUTF8());
        }
        else
        {
            const char* notFound = "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
            writeAll (notFound, (int) std::strlen (notFound));
        }
        closeSocket();
    }

    bool isStreamConnection() const { return isStream; }

    // Called from the server thread: queue one encoded MP3 chunk for
    // this phone. If the phone falls far behind, the oldest chunks are
    // dropped so the queue stays bounded and the phone skips ahead
    // instead of lagging further and further behind.
    void pushMp3Chunk (const std::shared_ptr<std::vector<uint8_t>>& chunk)
    {
        juce::ScopedLock lock (queueLock);
        mp3Queue.push_back (chunk);
        queueBytes += (int) chunk->size();
        while (queueBytes > kMaxStreamQueueBytes && mp3Queue.size() > 1)
        {
            queueBytes -= (int) mp3Queue.front()->size();
            mp3Queue.pop_front();
        }
        queueEvent.signal();
    }

    void closeSocket()
    {
        if (socket != nullptr)
            socket->close();
    }

private:
    static constexpr int kMaxStreamQueueBytes = 256 * 1024; // ~16 s at 128 kbps

    PhonePlayProcessor& owner;
    std::unique_ptr<juce::StreamingSocket> socket;
    bool isStream = false;
    std::deque<std::shared_ptr<std::vector<uint8_t>>> mp3Queue;
    juce::CriticalSection queueLock;
    juce::WaitableEvent queueEvent;
    int queueBytes = 0;

    // Reads the HTTP request (up to the blank line) and pulls the path
    // out of the request line. Returns false on timeout, close or
    // oversize.
    bool readHttpRequest (juce::String& pathOut)
    {
        juce::String request;
        auto deadline = juce::Time::getCurrentTime() + juce::RelativeTime::seconds (5.0);
        while (request.length() < 8192)
        {
            if (threadShouldExit()) return false;
            if (juce::Time::getCurrentTime() > deadline) return false;
            int ready = socket->waitUntilReady (true, 100);
            if (ready < 0) return false;
            if (ready == 0) continue;
            char buf[1024];
            int n = socket->read (buf, (int) sizeof (buf), false);
            if (n <= 0) return false;
            request += juce::String (buf, n);
            if (request.contains ("\r\n\r\n")) break;
        }
        if (! request.contains ("\r\n\r\n")) return false;
        juce::String requestLine = request.upToFirstOccurrenceOf ("\r\n", false, false);
        auto parts = juce::StringArray::fromTokens (requestLine, " ", "");
        if (parts.size() < 2) return false;
        pathOut = parts[1].upToFirstOccurrenceOf ("?", false, false);
        return true;
    }

    bool sendStreamHeaders()
    {
        juce::String header = "HTTP/1.1 200 OK\r\nContent-Type: audio/mpeg\r\n"
            "Cache-Control: no-cache, no-store\r\nConnection: keep-alive\r\n\r\n";
        return writeAll (header.toRawUTF8(), (int) header.getNumBytesAsUTF8());
    }

    bool sendJson (const juce::String& body)
    {
        juce::String header = "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: "
            + juce::String ((int) body.getNumBytesAsUTF8()) + "\r\nConnection: close\r\n\r\n";
        if (! writeAll (header.toRawUTF8(), (int) header.getNumBytesAsUTF8())) return false;
        return writeAll (body.toRawUTF8(), (int) body.getNumBytesAsUTF8());
    }

    // Loops a socket write until the whole buffer is sent (a single
    // send() can write fewer bytes than asked for).
    bool writeAll (const void* data, int numBytes)
    {
        if (socket == nullptr) return false;
        const uint8_t* p = (const uint8_t*) data;
        int remaining = numBytes;
        while (remaining > 0)
        {
            int n = socket->write (p, remaining);
            if (n <= 0) return false;
            p += n; remaining -= n;
        }
        return true;
    }

    // Bounds how long a send to a stalled phone can block (5 s), so a
    // stuck stream thread always exits on its own.
    void setSendTimeout()
    {
        if (socket == nullptr) return;
    #ifdef _WIN32
        DWORD timeoutMs = 5000;
        setsockopt ((SOCKET) socket->getRawSocketHandle(), SOL_SOCKET, SO_SNDTIMEO,
                    (const char*) &timeoutMs, (socklen_t) sizeof (timeoutMs));
    #else
        timeval tv{};
        tv.tv_sec = 5; tv.tv_usec = 0;
        setsockopt (socket->getRawSocketHandle(), SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof (tv));
    #endif
    }

    void runStreamLoop()
    {
        while (! threadShouldExit())
        {
            std::shared_ptr<std::vector<uint8_t>> chunk;
            {
                juce::ScopedLock lock (queueLock);
                if (! mp3Queue.empty())
                {
                    chunk = mp3Queue.front();
                    mp3Queue.pop_front();
                    queueBytes -= (int) chunk->size();
                }
            }
            if (chunk != nullptr)
            {
                if (! writeAll (chunk->data(), (int) chunk->size())) return;
                continue;
            }
            queueEvent.wait (100);
        }
    }
};

//==============================================================================
// Accepts phone connections and runs the MP3 encoder. The encoder
// follows the playing state: created when play starts (at the rate
// the processor picked in prepareToPlay), flushed and closed when
// play stops. A sample-rate change mid-session closes it too, so the
// next pass recreates it at the new rate.
struct PhonePlayProcessor::ServerThread : juce::Thread
{
    explicit ServerThread (PhonePlayProcessor& p)
        : Thread ("PhonePlayServer"), owner (p) {}

    void run() override
    {
        // Bind port 8080, then the next free port up to 8090.
        for (int port = 8080; port <= 8090; ++port)
        {
            auto candidate = std::make_unique<juce::StreamingSocket>();
            if (candidate->createListener (port))
            {
                listener = std::move (candidate);
                owner.serverPort.store (port);
                break;
            }
        }
        if (listener == nullptr) return; // no free port; UI shows it

        int16_t chunk[PhonePlayProcessor::kMp3ChunkSamples];
        while (! threadShouldExit())
        {
            if (listener->waitUntilReady (true, 5) > 0)
            {
                if (auto* raw = listener->waitForNextConnection())
                {
                    auto conn = std::make_shared<ClientConnection> (
                        owner, std::unique_ptr<juce::StreamingSocket> (raw));
                    {
                        juce::ScopedLock lock (connectionsLock);
                        connections.push_back (conn);
                    }
                    conn->startThread();
                }
            }
            pruneDeadConnections();
            runEncoder (chunk);
        }

        // Shutdown: stop the encoder, stop every client, clear the list.
        closeEncoder();
        {
            juce::ScopedLock lock (connectionsLock);
            for (auto& conn : connections)
            {
                conn->signalThreadShouldExit();
                conn->closeSocket();
            }
        }
        for (auto& conn : snapshotConnections())
            conn->waitForThreadToExit (2000);
        {
            juce::ScopedLock lock (connectionsLock);
            connections.clear();
        }
        if (listener != nullptr)
            listener->close();
        owner.serverPort.store (-1);
    }

    std::vector<std::shared_ptr<ClientConnection>> snapshotConnections()
    {
        juce::ScopedLock lock (connectionsLock);
        return connections;
    }

private:
    PhonePlayProcessor& owner;
    std::unique_ptr<juce::StreamingSocket> listener;
    juce::CriticalSection connectionsLock;
    std::vector<std::shared_ptr<ClientConnection>> connections;
    shine_t encoder = nullptr;
    int encoderRateCreated = 0;

    void pruneDeadConnections()
    {
        juce::ScopedLock lock (connectionsLock);
        connections.erase (
            std::remove_if (connections.begin(), connections.end(),
                            [] (const std::shared_ptr<ClientConnection>& c)
                            { return ! c->isThreadRunning(); }),
            connections.end());
    }

    static shine_t createEncoder (int sampleRate)
    {
        shine_config_t config;
        config.wave.channels = PCM_STEREO;
        config.wave.samplerate = sampleRate;
        shine_set_config_mpeg_defaults (&config.mpeg);
        config.mpeg.bitr = 128;
        config.mpeg.mode = STEREO;
        if (shine_check_config (sampleRate, 128) < 0) return nullptr;
        return shine_initialise (&config);
    }

    void closeEncoder()
    {
        if (encoder == nullptr) return;
        int written = 0;
        if (unsigned char* out = shine_flush (encoder, &written))
            if (written > 0) owner.broadcastMp3 (out, written);
        shine_close (encoder);
        encoder = nullptr;
        encoderRateCreated = 0;
    }

    void runEncoder (int16_t* chunk)
    {
        if (owner.isPlaying() && encoder == nullptr)
        {
            encoder = createEncoder (owner.getEncoderRate());
            if (encoder != nullptr)
                encoderRateCreated = owner.getEncoderRate();
        }
        if (encoder != nullptr
            && (! owner.isPlaying() || owner.getEncoderRate() != encoderRateCreated))
            closeEncoder();
        if (encoder == nullptr) return;

        int chunkSamples = shine_samples_per_pass (encoder) * 2;
        while (owner.fifo.getNumReady() >= chunkSamples)
        {
            int start1 = 0, size1 = 0, start2 = 0, size2 = 0;
            owner.fifo.prepareToRead (chunkSamples, start1, size1, start2, size2);
            int total = size1 + size2;
            if (total <= 0) break;
            for (int i = 0; i < size1; ++i) chunk[i] = owner.fifoBuffer[(size_t) (start1 + i)];
            for (int i = 0; i < size2; ++i) chunk[size1 + i] = owner.fifoBuffer[(size_t) (start2 + i)];
            owner.fifo.finishedRead (total);
            if (total < chunkSamples) break; // partial: wait for the rest
            int written = 0;
            unsigned char* out = shine_encode_buffer_interleaved (encoder, chunk, &written);
            if (out != nullptr && written > 0)
                owner.broadcastMp3 (out, written);
        }
    }
};

//==============================================================================

struct PhonePlayProcessor::MdnsThread : juce::Thread
{
    explicit MdnsThread (PhonePlayProcessor& p)
        : Thread ("PhonePlayMdns"), owner (p) {}

    void run() override
    {
    #ifdef _WIN32
        WSADATA wsa;
        if (WSAStartup (MAKEWORD (2, 2), &wsa) != 0) return;
    #endif
        SOCKET_TYPE fd = mdnsCreateSocket();
        if (! mdnsValidSocket (fd)) { mdnsCleanupWinsock(); return; }
        if (! mdnsBindAndJoin (fd))
        {
            // UDP 5353 is held (e.g. by Bonjour). mDNS stays off;
            // the QR code and the raw IP URL still work.
            mdnsCloseSocket (fd);
            mdnsCleanupWinsock();
            return;
        }
        running.store (true);
        sendAnnouncement (fd);
        int64_t lastAnnounce = juce::Time::currentTimeMillis();
        uint8_t buf[1500];
        while (! threadShouldExit())
        {
            sockaddr_in from{};
            socklen_t fromLen = (socklen_t) sizeof (from);
            int n = (int) recvfrom (fd, (char*) buf, sizeof (buf), 0,
                                    (sockaddr*) &from, &fromLen);
            if (n > 0)
            {
                std::vector<uint8_t> resp;
                if (mdnsBuildResponse (buf, n, owner.getLocalIPString(),
                                       owner.getServerPort(), resp))
                    sendto (fd, (const char*) resp.data(), (int) resp.size(), 0,
                            (sockaddr*) &from, fromLen);
            }
            if (juce::Time::currentTimeMillis() - lastAnnounce > 60000)
            {
                sendAnnouncement (fd);
                lastAnnounce = juce::Time::currentTimeMillis();
            }
        }
        running.store (false);
        mdnsCloseSocket (fd);
        mdnsCleanupWinsock();
    }

    bool isRunning() const { return running.load(); }

private:
    PhonePlayProcessor& owner;
    std::atomic<bool> running { false };

#ifdef _WIN32
    using SOCKET_TYPE = SOCKET;
    static bool mdnsValidSocket (SOCKET_TYPE s) { return s != INVALID_SOCKET; }
    static void mdnsCloseSocket (SOCKET_TYPE s) { closesocket (s); }
    static void mdnsCleanupWinsock() { WSACleanup(); }
#else
    using SOCKET_TYPE = int;
    static bool mdnsValidSocket (SOCKET_TYPE s) { return s >= 0; }
    static void mdnsCloseSocket (SOCKET_TYPE s) { ::close (s); }
    static void mdnsCleanupWinsock() {}
#endif

    SOCKET_TYPE mdnsCreateSocket()
    {
        SOCKET_TYPE fd = socket (AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (! mdnsValidSocket (fd)) return fd;
        int reuse = 1;
        setsockopt (fd, SOL_SOCKET, SO_REUSEADDR, (const char*) &reuse, (socklen_t) sizeof (reuse));
        // Receive timeout so the loop checks the announce timer and the
        // exit flag even when no packet arrives.
    #ifdef _WIN32
        DWORD timeoutMs = 100;
        setsockopt (fd, SOL_SOCKET, SO_RCVTIMEO, (const char*) &timeoutMs, (socklen_t) sizeof (timeoutMs));
    #else
        timeval tv{};
        tv.tv_sec = 0;
        tv.tv_usec = 100000;
        setsockopt (fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof (tv));
    #endif
        return fd;
    }

    bool mdnsBindAndJoin (SOCKET_TYPE fd)
    {
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl (INADDR_ANY);
        addr.sin_port = htons (kMdnsPort);
        if (bind (fd, (sockaddr*) &addr, (socklen_t) sizeof (addr)) != 0)
            return false;
        ip_mreq mreq{};
        mreq.imr_multiaddr.s_addr = inet_addr ("224.0.0.251");
        mreq.imr_interface.s_addr = htonl (INADDR_ANY);
        if (setsockopt (fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, (const char*) &mreq, (socklen_t) sizeof (mreq)) != 0)
            return false;
        // Announcements go out with TTL 255, as mDNS requires.
    #ifdef _WIN32
        DWORD ttl = 255;
        setsockopt (fd, IPPROTO_IP, IP_MULTICAST_TTL, (const char*) &ttl, (socklen_t) sizeof (ttl));
    #else
        uint8_t ttl = 255;
        setsockopt (fd, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof (ttl));
    #endif
        return true;
    }

    void sendAnnouncement (SOCKET_TYPE fd)
    {
        std::vector<uint8_t> packet;
        mdnsBuildAnnouncement (owner.getLocalIPString(), owner.getServerPort(), packet);
        sockaddr_in dest{};
        dest.sin_family = AF_INET;
        dest.sin_port = htons (kMdnsPort);
        dest.sin_addr.s_addr = inet_addr ("224.0.0.251");
        sendto (fd, (const char*) packet.data(), (int) packet.size(), 0,
                (sockaddr*) &dest, (socklen_t) sizeof (dest));
    }
};

bool PhonePlayProcessor::isMdnsRunning() const
{
    return mdns != nullptr && mdns->isRunning();
}

//==============================================================================
PhonePlayProcessor::PhonePlayProcessor()
    : AudioProcessor (BusesProperties().withInput ("Input", juce::AudioChannelSet::stereo(), true)
                                      .withOutput ("Output", juce::AudioChannelSet::stereo(), true)),
      fifo (kFifoCapacitySamples)
{
    fifoBuffer.resize ((size_t) kFifoCapacitySamples, 0);
    localIP = getLocalIPAddress();
#ifndef _WIN32
    // A phone that closes the page (or drops off Wi-Fi) must not kill
    // the host: writing to a closed socket raises SIGPIPE by default,
    // and JUCE's socket write does not use MSG_NOSIGNAL. Ignoring the
    // signal turns the write into a plain error, which the server
    // already handles by dropping the client.
    std::signal (SIGPIPE, SIG_IGN);
#endif
    server = std::make_unique<ServerThread> (*this);
    server->startThread();
    mdns = std::make_unique<MdnsThread> (*this);
    mdns->startThread();
}

PhonePlayProcessor::~PhonePlayProcessor()
{
    if (mdns != nullptr)
    {
        mdns->stopThread (2000);
        mdns = nullptr;
    }
    if (server != nullptr)
    {
        server->stopThread (2000);
        server = nullptr;
    }
}

void PhonePlayProcessor::broadcastMp3 (const uint8_t* data, int numBytes)
{
    if (server == nullptr) return;
    auto chunk = std::make_shared<std::vector<uint8_t>> (data, data + numBytes);
    for (auto& conn : server->snapshotConnections())
        if (conn->isStreamConnection() && conn->isThreadRunning())
            conn->pushMp3Chunk (chunk);
}

//==============================================================================
class PhonePlayEditor : public juce::AudioProcessorEditor, private juce::Timer
{
public:
    explicit PhonePlayEditor (PhonePlayProcessor& p)
        : juce::AudioProcessorEditor (p), processor (p)
    {
        setSize (360, 400);

        // Big version label, so nobody has to guess which build is
        // loaded (v1 and v2 looked identical; v2's only tell was a
        // faded click on the phone).
        versionLabel.setText ("PhonePlay v3", juce::dontSendNotification);
        versionLabel.setJustificationType (juce::Justification::centred);
        versionLabel.setFont (juce::Font (26.0f, juce::Font::bold));
        addAndMakeVisible (versionLabel);

        playButton.setButtonText ("Play");
        playButton.setColour (juce::TextButton::buttonColourId, juce::Colour (0xFFFF7A1A));
        playButton.setColour (juce::TextButton::textColourOnId, juce::Colours::white);
        playButton.setColour (juce::TextButton::textColourOffId, juce::Colours::white);
        playButton.onClick = [this] { processor.setPlaying (! processor.isPlaying()); };
        addAndMakeVisible (playButton);

        // QR code of the phone URL: scan it with the phone camera,
        // the page opens. Zero typing.
        addAndMakeVisible (qrImage);

        urlLabel.setJustificationType (juce::Justification::centred);
        urlLabel.setFont (juce::Font (16.0f));
        addAndMakeVisible (urlLabel);

        // Typed fallback when mDNS is up: http://phoneplay.local.
        // Hidden when mDNS is off (the raw IP URL above still works).
        mdnsLabel.setJustificationType (juce::Justification::centred);
        mdnsLabel.setFont (juce::Font (14.0f));
        mdnsLabel.setColour (juce::Label::textColourId, juce::Colours::grey);
        addAndMakeVisible (mdnsLabel);

        // Status display: server state (port, phones connected),
        // stream state (MP3 on/off), transport state as read from the
        // playhead, and the last failure note.
        statusLabel.setJustificationType (juce::Justification::centred);
        statusLabel.setFont (juce::Font (14.0f));
        statusLabel.setColour (juce::Label::textColourId, juce::Colours::grey);
        addAndMakeVisible (statusLabel);

        transportLabel.setJustificationType (juce::Justification::centred);
        transportLabel.setFont (juce::Font (14.0f));
        transportLabel.setColour (juce::Label::textColourId, juce::Colours::grey);
        addAndMakeVisible (transportLabel);

        noteLabel.setJustificationType (juce::Justification::centred);
        noteLabel.setFont (juce::Font (13.0f));
        noteLabel.setColour (juce::Label::textColourId, juce::Colours::grey);
        noteLabel.setText ("Same Wi-Fi only", juce::dontSendNotification);
        addAndMakeVisible (noteLabel);

        startTimerHz (30);
        refresh();
    }

    void resized() override
    {
        versionLabel.setBounds (10, 4, 340, 30);
        playButton.setBounds (80, 40, 200, 56);
        qrImage.setBounds (95, 104, 170, 170);
        urlLabel.setBounds (10, 280, 340, 20);
        mdnsLabel.setBounds (10, 302, 340, 18);
        statusLabel.setBounds (10, 322, 340, 18);
        transportLabel.setBounds (10, 342, 340, 18);
        noteLabel.setBounds (10, 362, 340, 18);
    }

private:
    PhonePlayProcessor& processor;
    juce::TextButton playButton;
    juce::ImageComponent qrImage;
    juce::Label versionLabel;
    juce::Label urlLabel;
    juce::Label mdnsLabel;
    juce::Label statusLabel;
    juce::Label transportLabel;
    juce::Label noteLabel;
    juce::String lastQrUrl;
    int ticksSinceIpRefresh = 0;

    void timerCallback() override { refresh(); }

    void refresh()
    {
        bool playing = processor.isPlaying();
        playButton.setButtonText (playing ? "Stop" : "Play");
        playButton.setColour (juce::TextButton::buttonColourId,
                              playing ? juce::Colour (0xFFC0392B)
                                      : juce::Colour (0xFFFF7A1A));
        // Re-read the LAN IP every 5 seconds; the URL and QR follow
        // if the PC gets a new address.
        if (++ticksSinceIpRefresh >= 150)
        {
            ticksSinceIpRefresh = 0;
            processor.refreshNetwork();
        }
        juce::String url = processor.getURL();
        urlLabel.setText (url, juce::dontSendNotification);
        if (url != lastQrUrl)
        {
            lastQrUrl = url;
            qrImage.setImage (renderQrCode (url, 180));
        }
        mdnsLabel.setText (processor.isMdnsRunning() ? processor.getMdnsUrl()
                                                      : juce::String(),
                           juce::dontSendNotification);
        int clients = processor.getClientCount();
        juce::String status = (processor.getServerPort() > 0)
            ? "Server: port " + juce::String (processor.getServerPort())
            : "Server: not running";
        status += (clients > 0)
            ? " - " + juce::String (clients) + (clients == 1 ? " phone" : " phones")
            : " - no phone";
        status += playing ? " - MP3 stream on" : " - MP3 stream off";
        statusLabel.setText (status, juce::dontSendNotification);
        transportLabel.setText ("Transport: " + processor.getTransportState(),
                               juce::dontSendNotification);
        juce::String note = processor.getTransportNote();
        noteLabel.setText (note.isNotEmpty() ? note : "Same Wi-Fi only",
                          juce::dontSendNotification);
    }
};

juce::AudioProcessorEditor* PhonePlayProcessor::createEditor()
{
    return new PhonePlayEditor (*this);
}

juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter()
{
    return new PhonePlayProcessor();
}
