// PhonePlay v2 by j5002 — VST3 effect, Windows 64-bit.
// One big Play/Stop button, last on the Studio One master/main bus.
// The plugin runs a small web server on the local network (port 8080).
// Open the shown URL on a phone (same Wi-Fi, no app install) and the
// phone page plays the mix and has its own Play/Stop button.
// Reaching the page is trivial: scan the QR code in the plugin UI
// (zero typing), or type http://phoneplay.local (mDNS), or use the
// raw IP URL shown under the QR code.
// Play: start the Studio One transport (spacebar, see below), mute the
// plugin output (PC speakers go silent) and stream the stereo mix to
// the phone over WebSocket as 16-bit PCM. Stop: stop streaming, unmute
// the plugin output and stop the transport (spacebar again).
// Limits (by design): same Wi-Fi network only; latency is roughly a
// fraction of a second (fine for listening to a mix, not for live
// playing or recording); the spacebar trick needs Studio One as the
// foreground window.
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
// Small SHA-1 (JUCE has no SHA-1). Needed for the WebSocket handshake:
// Sec-WebSocket-Accept = base64 (SHA1 (key + GUID)).
namespace
{
    struct Sha1
    {
        uint32_t h[5] = { 0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0 };
        uint64_t len = 0;
        uint8_t block[64] = {};
        size_t blockLen = 0;

        static uint32_t rol (uint32_t v, int n) { return (v << n) | (v >> (32 - n)); }

        void processBlock (const uint8_t* p)
        {
            uint32_t w[80];
            for (int i = 0; i < 16; ++i)
                w[i] = ((uint32_t) p[i * 4] << 24) | ((uint32_t) p[i * 4 + 1] << 16)
                     | ((uint32_t) p[i * 4 + 2] << 8) | (uint32_t) p[i * 4 + 3];
            for (int i = 16; i < 80; ++i)
                w[i] = rol (w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
            uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
            for (int i = 0; i < 80; ++i)
            {
                uint32_t f = 0, k = 0;
                if (i < 20)       { f = (b & c) | ((~b) & d); k = 0x5A827999; }
                else if (i < 40)  { f = b ^ c ^ d; k = 0x6ED9EBA1; }
                else if (i < 60)  { f = (b & c) | (b & d) | (c & d); k = 0x8F1BBCDC; }
                else              { f = b ^ c ^ d; k = 0xCA62C1D6; }
                uint32_t t = rol (a, 5) + f + e + k + w[i];
                e = d; d = c; c = rol (b, 30); b = a; a = t;
            }
            h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e;
        }

        void update (const void* data, size_t size)
        {
            const uint8_t* p = (const uint8_t*) data;
            len += size;
            while (size > 0)
            {
                size_t take = juce::jmin (size, 64 - blockLen);
                std::memcpy (block + blockLen, p, take);
                blockLen += take; p += take; size -= take;
                if (blockLen == 64) { processBlock (block); blockLen = 0; }
            }
        }

        // Returns the 20-byte digest.
        void finish (uint8_t out[20])
        {
            uint64_t bits = len * 8;
            uint8_t pad = 0x80;
            update (&pad, 1);
            uint8_t zero = 0;
            while (blockLen != 56) update (&zero, 1);
            uint8_t lenBytes[8];
            for (int i = 0; i < 8; ++i) lenBytes[i] = (uint8_t) (bits >> (56 - 8 * i));
            // Feed the length without touching `len` again.
            for (int i = 0; i < 8; ++i)
            {
                block[blockLen++] = lenBytes[i];
                if (blockLen == 64) { processBlock (block); blockLen = 0; }
            }
            for (int i = 0; i < 5; ++i)
            {
                out[i * 4]     = (uint8_t) (h[i] >> 24);
                out[i * 4 + 1] = (uint8_t) (h[i] >> 16);
                out[i * 4 + 2] = (uint8_t) (h[i] >> 8);
                out[i * 4 + 3] = (uint8_t) h[i];
            }
        }
    };

    juce::String websocketAcceptKey (const juce::String& clientKey)
    {
        static const char* guid = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
        juce::String joined = clientKey + guid;
        Sha1 sha;
        sha.update (joined.toRawUTF8(), joined.getNumBytesAsUTF8());
        uint8_t digest[20];
        sha.finish (digest);
        return juce::Base64::toBase64 (digest, 20);
    }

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
// Audio comes over the WebSocket as 16-bit PCM stereo. The page queues
// it and plays it through the Web Audio API with a small jitter buffer.
namespace
{
    const char* kPhonePage = R"HTML(<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1, maximum-scale=1, user-scalable=no">
<title>PhonePlay</title>
<style>
  body { margin: 0; background: #111; color: #eee; font-family: sans-serif; text-align: center; }
  h1 { font-size: 28px; margin: 28px 0 8px; }
  #status { font-size: 16px; color: #aaa; margin: 8px 0 24px; min-height: 22px; }
  #playBtn { width: 220px; height: 220px; border-radius: 50%; border: none;
             background: #ff7a1a; color: #fff; font-size: 34px; font-weight: bold; }
  #playBtn.stop { background: #c0392b; }
  #rate { font-size: 14px; color: #777; margin-top: 24px; }
</style>
</head>
<body>
<h1>PhonePlay</h1>
<div id="status">Connecting...</div>
<button id="playBtn">Play</button>
<div id="rate"></div>
<script>
let ws = null;
let ctx = null;
let master = null;
let sampleRate = 44100;
let playing = false;
let queue = [];
let nextTime = 0;
const statusEl = document.getElementById('status');
const btn = document.getElementById('playBtn');
const rateEl = document.getElementById('rate');

function setStatus (t) { statusEl.textContent = t; }
function setPlaying (p) {
  playing = p;
  btn.textContent = p ? 'Stop' : 'Play';
  btn.classList.toggle('stop', p);
  if (!p) { queue = []; nextTime = 0; }
  // Fade the phone audio in and out so the audio session start does
  // not pop on the phone speaker.
  if (master && ctx) {
    const t = ctx.currentTime;
    master.gain.cancelScheduledValues(t);
    if (p) {
      master.gain.setValueAtTime(0, t);
      master.gain.linearRampToValueAtTime(1, t + 0.1);
    } else {
      master.gain.setValueAtTime(master.gain.value, t);
      master.gain.linearRampToValueAtTime(0, t + 0.05);
    }
  }
}

function schedule () {
  if (!ctx || !playing) return;
  if (nextTime < ctx.currentTime) nextTime = ctx.currentTime + 0.05;
  while (queue.length > 0 && nextTime < ctx.currentTime + 0.30) {
    const f = queue.shift();
    const frames = f.length / 2;
    const buf = ctx.createBuffer(2, frames, sampleRate);
    const l = buf.getChannelData(0), r = buf.getChannelData(1);
    for (let i = 0; i < frames; i++) { l[i] = f[i * 2]; r[i] = f[i * 2 + 1]; }
    const src = ctx.createBufferSource();
    src.buffer = buf;
    src.connect(master || ctx.destination);
    src.start(nextTime);
    nextTime += frames / sampleRate;
  }
}

function connect () {
  ws = new WebSocket('ws://' + location.host + '/ws');
  ws.binaryType = 'arraybuffer';
  ws.onopen = function () { setStatus('Connected'); };
  ws.onmessage = function (e) {
    if (typeof e.data === 'string') {
      let m = null;
      try { m = JSON.parse(e.data); } catch (err) { return; }
      if (m.type === 'hello') {
        sampleRate = m.sampleRate || 44100;
        rateEl.textContent = sampleRate + ' Hz stereo';
      } else if (m.type === 'status') {
        setPlaying(!!m.playing);
        if (m.playing) setStatus('Streaming');
        else setStatus('Connected');
      }
    } else {
      if (!playing) return;
      const pcm = new Int16Array(e.data);
      const f = new Float32Array(pcm.length);
      for (let i = 0; i < pcm.length; i++) f[i] = pcm[i] / 32768;
      queue.push(f);
      schedule();
    }
  };
  ws.onclose = function () {
    setStatus('Disconnected - retrying...');
    setPlaying(false);
    setTimeout(connect, 2000);
  };
  ws.onerror = function () { setStatus('Connection error - retrying...'); };
}

btn.onclick = function () {
  if (!ctx) {
    ctx = new (window.AudioContext || window.webkitAudioContext)();
    master = ctx.createGain();
    master.gain.value = 0;
    master.connect(ctx.destination);
  }
  if (ctx.state === 'suspended') ctx.resume();
  if (ws && ws.readyState === WebSocket.OPEN) {
    ws.send(JSON.stringify({ cmd: playing ? 'stop' : 'play' }));
  } else {
    setStatus('Not connected yet - retrying...');
  }
  if (playing && master) {
    master.gain.setValueAtTime(0, ctx.currentTime);
    master.gain.linearRampToValueAtTime(1, ctx.currentTime + 0.1);
  }
};

connect();
</script>
</body>
</html>
)HTML";
}

//==============================================================================
// Windows transport control: find the Studio One window and send a
// spacebar keypress (SendInput VK_SPACE). VST3 has no host transport API.
//
// v1 found the window by its title text ("studio one"), which proved
// fragile: on a real Studio One 8 install the search came up empty,
// the transport never started, and the phone got silence. v2 finds it
// by process instead — the plugin runs inside Studio One, so the
// biggest visible top-level window in our own process IS the main
// window. Title search stays only as a fallback.
#ifdef _WIN32
namespace
{
    static HWND g_foundStudioOneWindow = nullptr;
    static LONG g_foundArea = 0;

    // Pass 1: largest visible unowned top-level window in our process.
    static BOOL CALLBACK findOwnMainWindowProc (HWND hwnd, LPARAM)
    {
        if (! IsWindowVisible (hwnd)) return TRUE;
        if (GetWindow (hwnd, GW_OWNER) != nullptr) return TRUE;
        DWORD pid = 0;
        GetWindowThreadProcessId (hwnd, &pid);
        if (pid != GetCurrentProcessId()) return TRUE;
        RECT r {};
        if (! GetWindowRect (hwnd, &r)) return TRUE;
        LONG area = (r.right - r.left) * (r.bottom - r.top);
        if (area > g_foundArea)
        {
            g_foundArea = area;
            g_foundStudioOneWindow = hwnd;
        }
        return TRUE;
    }

    // Pass 2 (fallback): title contains "studio one".
    static BOOL CALLBACK findStudioOneWindowProc (HWND hwnd, LPARAM)
    {
        if (! IsWindowVisible (hwnd)) return TRUE;
        char title[512] = {};
        if (GetWindowTextA (hwnd, title, (int) sizeof (title)) <= 0) return TRUE;
        std::string t = title;
        std::transform (t.begin(), t.end(), t.begin(),
                        [] (unsigned char c) { return (char) std::tolower (c); });
        if (t.find ("studio one") != std::string::npos)
        {
            g_foundStudioOneWindow = hwnd;
            return FALSE; // stop
        }
        return TRUE;
    }

    static HWND findStudioOneWindow()
    {
        g_foundStudioOneWindow = nullptr;
        g_foundArea = 0;
        EnumWindows (findOwnMainWindowProc, 0);
        if (g_foundStudioOneWindow != nullptr) return g_foundStudioOneWindow;
        EnumWindows (findStudioOneWindowProc, 0);
        return g_foundStudioOneWindow;
    }

    static bool sendSpacebarToStudioOne()
    {
        HWND hwnd = findStudioOneWindow();
        if (hwnd == nullptr) return false;
        // The call can come from the phone's network thread, which
        // Windows blocks from stealing focus. Attach our input to the
        // foreground thread first, then put the main window in front
        // and move keyboard focus onto it — otherwise the spacebar
        // lands in the plugin editor (or its Play button) and the
        // transport never toggles.
        HWND fg = GetForegroundWindow();
        DWORD fgThread = (fg != nullptr) ? GetWindowThreadProcessId (fg, nullptr) : 0;
        DWORD myThread = GetCurrentThreadId();
        bool attached = false;
        if (fgThread != 0 && fgThread != myThread)
            attached = AttachThreadInput (myThread, fgThread, TRUE) != 0;
        SetForegroundWindow (hwnd);
        SetFocus (hwnd);
        Sleep (50);
        INPUT input[2] = {};
        input[0].type = INPUT_KEYBOARD;
        input[0].ki.wVk = VK_SPACE;
        input[1].type = INPUT_KEYBOARD;
        input[1].ki.wVk = VK_SPACE;
        input[1].ki.dwFlags = KEYEVENTF_KEYUP;
        bool ok = SendInput (2, input, sizeof (INPUT)) == 2;
        if (attached) AttachThreadInput (myThread, fgThread, FALSE);
        return ok;
    }
}
#endif

//==============================================================================
class PhonePlayProcessor : public juce::AudioProcessor
{
public:
    PhonePlayProcessor();
    ~PhonePlayProcessor() override;

    //--- AudioProcessor -------------------------------------------------------
    const juce::String getName() const override { return "PhonePlay v2"; }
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
            // Capture the input for the phone stream, then mute the
            // output (PC speakers go silent).
            writeToFifo (buffer);
            buffer.clear();
        }
        // Not playing: do nothing — the input passes through untouched.
    }

    void getStateInformation (juce::MemoryBlock&) override {}
    void setStateInformation (const void*, int) override {}

    //--- PhonePlay ------------------------------------------------------------
    // Thread-safe: the editor button and the phone commands both call
    // this. Flips the playing state and drives the Studio One transport.
    // The FIFO reset only runs when turning on (no audio thread writes
    // while stopped, so the reset cannot race a write).
    void setPlaying (bool shouldPlay)
    {
        if (playing.load() == shouldPlay) return;
        playing.store (shouldPlay);
        if (shouldPlay)
            fifo.reset();
        triggerTransport (shouldPlay);
        broadcastStatus();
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
    static constexpr int kStreamChunkSamples = 1024;    // int16 samples per WebSocket frame (512 stereo frames)

    std::atomic<bool> playing { false };
    std::atomic<bool> hasPlayheadState { false };
    std::atomic<bool> hostPlayingCached { false };
    std::atomic<int> serverPort { -1 };
    std::atomic<int> clientCount { 0 };
    juce::String localIP;
    mutable juce::CriticalSection ipLock;
    juce::String transportNote;
    float currentSampleRate = 44100.0f;

    juce::String getLocalIP() const
    {
        juce::ScopedLock lock (ipLock);
        return localIP;
    }

    juce::AbstractFifo fifo;
    std::vector<int16_t> fifoBuffer;

    void writeToFifo (const juce::AudioBuffer<float>& buffer)
    {
        int numSamples = buffer.getNumSamples();
        int numCh = buffer.getNumChannels();
        int total = numSamples * 2;
        int start1 = 0, size1 = 0, start2 = 0, size2 = 0;
        fifo.prepareToWrite (total, start1, size1, start2, size2);
        auto writeRange = [&] (int start, int size)
        {
            for (int i = 0; i < size; ++i)
            {
                int frame = (start + i) / 2;
                int ch = (start + i) % 2;
                int srcCh = (numCh > 1) ? ch : 0;
                float v = (frame < numSamples) ? buffer.getSample (srcCh, frame) : 0.0f;
                fifoBuffer[(size_t) (start + i)] =
                    (int16_t) (juce::jlimit (-1.0f, 1.0f, v) * 32767.0f);
            }
        };
        writeRange (start1, size1);
        writeRange (start2, size2);
        fifo.finishedWrite (size1 + size2);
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

    void broadcastStatus();
    void broadcastPcm (const int16_t* data, int numSamples);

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
struct PhonePlayProcessor::ClientConnection : juce::Thread
{
    ClientConnection (PhonePlayProcessor& p, std::unique_ptr<juce::StreamingSocket> s)
        : Thread ("PhonePlayClient"), owner (p), socket (std::move (s)) {}

    void run() override
    {
        if (! readHttpRequest())
        {
            closeSocket();
            return;
        }
        if (isWebSocket)
        {
            owner.clientCount.fetch_add (1);
            sendText (helloMessage());
            owner.broadcastStatus();
            runWebSocketLoop();
            owner.clientCount.fetch_sub (1);
            owner.broadcastStatus();
        }
        closeSocket();
    }

    bool isWebSocketConnection() const { return isWebSocket; }

    bool sendText (const juce::String& text)
    {
        auto utf8 = text.toRawUTF8();
        return sendFrame (0x1, utf8, (int) text.getNumBytesAsUTF8());
    }

    bool sendBinary (const void* data, int numBytes)
    {
        return sendFrame (0x2, data, numBytes);
    }

    void closeSocket()
    {
        juce::ScopedLock lock (socketLock);
        if (socket != nullptr)
            socket->close();
    }

private:
    PhonePlayProcessor& owner;
    std::unique_ptr<juce::StreamingSocket> socket;
    juce::CriticalSection socketLock;
    bool isWebSocket = false;

    juce::String helloMessage() const
    {
        return "{\"type\":\"hello\",\"sampleRate\":" + juce::String ((int) owner.getCurrentSampleRate())
             + ",\"channels\":2}";
    }

    bool readExact (void* dest, int numBytes)
    {
        uint8_t* p = (uint8_t*) dest;
        int remaining = numBytes;
        while (remaining > 0)
        {
            if (threadShouldExit()) return false;
            int ready = socket->waitUntilReady (true, 100);
            if (ready < 0) return false;
            if (ready == 0) continue;
            int n = socket->read (p, remaining, false);
            if (n <= 0) return false;
            p += n; remaining -= n;
        }
        return true;
    }

    // Reads the HTTP request (up to the blank line). Returns false on
    // timeout, close or oversize. Sets isWebSocket for an upgrade.
    bool readHttpRequest()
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

        auto lower = request.toLowerCase();
        juce::String requestLine = request.upToFirstOccurrenceOf ("\r\n", false, false);
        if (requestLine.startsWith ("GET /ws")
            && lower.contains ("upgrade: websocket")
            && lower.contains ("sec-websocket-key:"))
        {
            juce::String key = request.fromFirstOccurrenceOf ("Sec-WebSocket-Key:", false, false)
                                       .upToFirstOccurrenceOf ("\r\n", false, false).trim();
            // The header search above used the lower-case copy; pull the
            // key case-insensitively by scanning the lines.
            if (key.isEmpty())
            {
                for (auto& line : juce::StringArray::fromLines (request))
                {
                    if (line.toLowerCase().startsWith ("sec-websocket-key:"))
                    {
                        key = line.fromFirstOccurrenceOf (":", false, false).trim();
                        break;
                    }
                }
            }
            juce::String response = "HTTP/1.1 101 Switching Protocols\r\n"
                "Upgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Accept: "
                + websocketAcceptKey (key) + "\r\n\r\n";
            {
                juce::ScopedLock lock (socketLock);
                if (socket->write (response.toRawUTF8(), (int) response.getNumBytesAsUTF8()) <= 0)
                    return false;
            }
            isWebSocket = true;
            return true;
        }
        if (requestLine.startsWith ("GET / "))
        {
            juce::String page = kPhonePage;
            juce::String header = "HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=utf-8\r\nContent-Length: "
                + juce::String ((int) page.getNumBytesAsUTF8()) + "\r\nConnection: close\r\n\r\n";
            {
                juce::ScopedLock lock (socketLock);
                socket->write (header.toRawUTF8(), (int) header.getNumBytesAsUTF8());
                socket->write (page.toRawUTF8(), (int) page.getNumBytesAsUTF8());
            }
            return false; // page served; the connection closes
        }
        {
            juce::String notFound = "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
            juce::ScopedLock lock (socketLock);
            socket->write (notFound.toRawUTF8(), (int) notFound.getNumBytesAsUTF8());
        }
        return false;
    }

    void runWebSocketLoop()
    {
        while (! threadShouldExit())
        {
            uint8_t header[2];
            if (! readExact (header, 2)) return;
            uint8_t opcode = header[0] & 0x0F;
            bool masked = (header[1] & 0x80) != 0;
            uint64_t payloadLen = header[1] & 0x7F;
            if (payloadLen == 126)
            {
                uint8_t ext[2];
                if (! readExact (ext, 2)) return;
                payloadLen = ((uint64_t) ext[0] << 8) | ext[1];
            }
            else if (payloadLen == 127)
            {
                uint8_t ext[8];
                if (! readExact (ext, 8)) return;
                payloadLen = 0;
                for (int i = 0; i < 8; ++i) payloadLen = (payloadLen << 8) | ext[i];
            }
            if (payloadLen > 1024 * 1024) return; // sanity cap
            uint8_t mask[4] = {};
            if (masked && ! readExact (mask, 4)) return;
            std::vector<uint8_t> payload ((size_t) payloadLen);
            if (payloadLen > 0 && ! readExact (payload.data(), (int) payloadLen)) return;
            if (masked)
                for (size_t i = 0; i < payload.size(); ++i)
                    payload[i] ^= mask[i % 4];

            if (opcode == 0x8) return; // close
            if (opcode == 0x9) // ping -> pong
            {
                sendFrame (0xA, payload.data(), (int) payload.size());
                continue;
            }
            if (opcode == 0x1) // text: a command from the phone
            {
                juce::String text ((const char*) payload.data(), payload.size());
                if (auto json = juce::JSON::parse (text))
                {
                    if (auto* obj = json.getDynamicObject())
                    {
                        juce::String cmd = obj->getProperty ("cmd").toString();
                        if (cmd.isNotEmpty())
                            owner.onPhoneCommand (cmd);
                    }
                }
            }
            // Binary frames from a phone carry no audio; ignore them.
        }
    }

    // Loops a socket write until the whole buffer is sent (a single
    // send() can write fewer bytes than asked for).
    bool writeAll (const void* data, int numBytes)
    {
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

    bool sendFrame (uint8_t opcode, const void* payload, int payloadSize)
    {
        uint8_t header[10];
        int headerLen = 0;
        header[0] = (uint8_t) (0x80 | opcode);
        if (payloadSize < 126)
        {
            header[1] = (uint8_t) payloadSize;
            headerLen = 2;
        }
        else if (payloadSize <= 0xFFFF)
        {
            header[1] = 126;
            header[2] = (uint8_t) (payloadSize >> 8);
            header[3] = (uint8_t) payloadSize;
            headerLen = 4;
        }
        else
        {
            header[1] = 127;
            for (int i = 0; i < 8; ++i)
                header[2 + i] = (uint8_t) (payloadSize >> (56 - 8 * i));
            headerLen = 10;
        }
        // No waitUntilReady() here: it takes the socket's read lock for
        // the whole select() wait, and the client thread sits in that
        // wait almost constantly, so the check always fails and no PCM
        // ever leaves. JUCE's write takes no lock and a send() from the
        // server thread runs fine beside the client's reads.
        juce::ScopedLock lock (socketLock);
        if (socket == nullptr || ! socket->isConnected()) return false;
        if (! writeAll (header, headerLen)) return false;
        if (payloadSize > 0 && ! writeAll (payload, payloadSize)) return false;
        return true;
    }
};

//==============================================================================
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

        int16_t chunk[kStreamChunkSamples];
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
            // Drain the stream FIFO and broadcast each chunk to the phones.
            while (owner.fifo.getNumReady() >= kStreamChunkSamples)
            {
                int start1 = 0, size1 = 0, start2 = 0, size2 = 0;
                owner.fifo.prepareToRead (kStreamChunkSamples, start1, size1, start2, size2);
                int total = size1 + size2;
                if (total <= 0) break;
                for (int i = 0; i < size1; ++i) chunk[i] = owner.fifoBuffer[(size_t) (start1 + i)];
                for (int i = 0; i < size2; ++i) chunk[size1 + i] = owner.fifoBuffer[(size_t) (start2 + i)];
                owner.fifo.finishedRead (total);
                owner.broadcastPcm (chunk, total);
                if (total < kStreamChunkSamples) break;
            }
        }

        // Shutdown: stop every client, then clear the list.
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

    void pruneDeadConnections()
    {
        juce::ScopedLock lock (connectionsLock);
        connections.erase (
            std::remove_if (connections.begin(), connections.end(),
                            [] (const std::shared_ptr<ClientConnection>& c)
                            { return ! c->isThreadRunning(); }),
            connections.end());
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

void PhonePlayProcessor::broadcastStatus()
{
    if (server == nullptr) return;
    juce::String msg = "{\"type\":\"status\",\"playing\":";
    msg += isPlaying() ? "true" : "false";
    msg += "}";
    for (auto& conn : server->snapshotConnections())
        if (conn->isWebSocketConnection() && conn->isThreadRunning())
            conn->sendText (msg);
}

void PhonePlayProcessor::broadcastPcm (const int16_t* data, int numSamples)
{
    if (server == nullptr) return;
    for (auto& conn : server->snapshotConnections())
        if (conn->isWebSocketConnection() && conn->isThreadRunning())
            conn->sendBinary (data, numSamples * (int) sizeof (int16_t));
}

//==============================================================================
class PhonePlayEditor : public juce::AudioProcessorEditor, private juce::Timer
{
public:
    explicit PhonePlayEditor (PhonePlayProcessor& p)
        : juce::AudioProcessorEditor (p), processor (p)
    {
        setSize (360, 400);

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

        statusLabel.setJustificationType (juce::Justification::centred);
        statusLabel.setFont (juce::Font (14.0f));
        statusLabel.setColour (juce::Label::textColourId, juce::Colours::grey);
        addAndMakeVisible (statusLabel);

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
        playButton.setBounds (80, 16, 200, 64);
        qrImage.setBounds (90, 92, 180, 180);
        urlLabel.setBounds (10, 282, 340, 22);
        mdnsLabel.setBounds (10, 306, 340, 20);
        statusLabel.setBounds (10, 330, 340, 20);
        noteLabel.setBounds (10, 366, 340, 18);
    }

private:
    PhonePlayProcessor& processor;
    juce::TextButton playButton;
    juce::ImageComponent qrImage;
    juce::Label urlLabel;
    juce::Label mdnsLabel;
    juce::Label statusLabel;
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
        juce::String status = (clients > 0)
            ? "Phone: connected (" + juce::String (clients) + ")"
            : "Phone: not connected";
        juce::String note = processor.getTransportNote();
        if (note.isNotEmpty())
            status += " - " + note;
        statusLabel.setText (status, juce::dontSendNotification);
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
