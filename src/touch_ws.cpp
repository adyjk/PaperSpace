#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include "touch_ws.h"
#include "common.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace ps {

namespace {

// ---------------------------------------------------------------- SHA1 / Base64
struct Sha1 {
    uint32_t h[5] = {0x67452301u, 0xEFCDAB89u, 0x98BADCFEu, 0x10325476u, 0xC3D2E1F0u};
    uint64_t len = 0;
    unsigned char buf[64]{};
    size_t idx = 0;

    static uint32_t Rol(uint32_t x, int n) { return (x << n) | (x >> (32 - n)); }

    void Block(const unsigned char* p) {
        uint32_t w[80]{};
        for (int i = 0; i < 16; ++i) {
            w[i] = (static_cast<uint32_t>(p[i * 4]) << 24) |
                   (static_cast<uint32_t>(p[i * 4 + 1]) << 16) |
                   (static_cast<uint32_t>(p[i * 4 + 2]) << 8) |
                   static_cast<uint32_t>(p[i * 4 + 3]);
        }
        for (int i = 16; i < 80; ++i) w[i] = Rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
        for (int i = 0; i < 80; ++i) {
            uint32_t f = 0, k = 0;
            if (i < 20) { f = (b & c) | ((~b) & d); k = 0x5A827999u; }
            else if (i < 40) { f = b ^ c ^ d; k = 0x6ED9EBA1u; }
            else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8F1BBCDCu; }
            else { f = b ^ c ^ d; k = 0xCA62C1D6u; }
            const uint32_t t = Rol(a, 5) + f + e + k + w[i];
            e = d; d = c; c = Rol(b, 30); b = a; a = t;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e;
    }

    void Update(const unsigned char* p, size_t n) {
        len += n;
        while (n) {
            const size_t take = std::min<size_t>(n, 64 - idx);
            std::memcpy(buf + idx, p, take);
            idx += take; p += take; n -= take;
            if (idx == 64) { Block(buf); idx = 0; }
        }
    }

    void Finish(unsigned char out[20]) {
        const uint64_t bits = len * 8;
        const unsigned char one = 0x80;
        Update(&one, 1);
        const unsigned char zero = 0;
        while (idx != 56) Update(&zero, 1);
        unsigned char lenb[8]{};
        for (int i = 0; i < 8; ++i) lenb[i] = static_cast<unsigned char>(bits >> (56 - 8 * i));
        Update(lenb, 8);
        for (int i = 0; i < 5; ++i) {
            out[i * 4] = static_cast<unsigned char>(h[i] >> 24);
            out[i * 4 + 1] = static_cast<unsigned char>(h[i] >> 16);
            out[i * 4 + 2] = static_cast<unsigned char>(h[i] >> 8);
            out[i * 4 + 3] = static_cast<unsigned char>(h[i]);
        }
    }
};

std::string Base64(const unsigned char* data, size_t len) {
    static const char tbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((len + 2) / 3) * 4);
    for (size_t i = 0; i < len; i += 3) {
        uint32_t v = static_cast<uint32_t>(data[i]) << 16;
        if (i + 1 < len) v |= static_cast<uint32_t>(data[i + 1]) << 8;
        if (i + 2 < len) v |= static_cast<uint32_t>(data[i + 2]);
        out.push_back(tbl[(v >> 18) & 63]);
        out.push_back(tbl[(v >> 12) & 63]);
        out.push_back(i + 1 < len ? tbl[(v >> 6) & 63] : '=');
        out.push_back(i + 2 < len ? tbl[v & 63] : '=');
    }
    return out;
}

std::string MakeAcceptKey(std::string_view key) {
    std::string s(key);
    s += "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
    unsigned char digest[20]{};
    Sha1 sh;
    sh.Update(reinterpret_cast<const unsigned char*>(s.data()), s.size());
    sh.Finish(digest);
    return Base64(digest, 20);
}

// ---------------------------------------------------------------- flat JSON
struct JVal {
    enum class Kind { String, Number, Bool, Null };
    Kind kind = Kind::Null;
    std::string str;
    double num = 0.0;
    bool b = false;
};

const char* SkipWs(const char* p, const char* end) {
    while (p < end && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) ++p;
    return p;
}

bool ParseJsonStringAt(const char*& p, const char* end, std::string& out) {
    out.clear();
    if (p >= end || *p != '"') return false;
    ++p;
    while (p < end) {
        unsigned char c = static_cast<unsigned char>(*p++);
        if (c == '"') return true;
        if (c < 0x20) return false;
        if (c == '\\') {
            if (p >= end) return false;
            const char e = *p++;
            switch (e) {
            case '"': out.push_back('"'); break;
            case '\\': out.push_back('\\'); break;
            case '/': out.push_back('/'); break;
            case 'b': out.push_back('\b'); break;
            case 'f': out.push_back('\f'); break;
            case 'n': out.push_back('\n'); break;
            case 'r': out.push_back('\r'); break;
            case 't': out.push_back('\t'); break;
            case 'u': {
                if (end - p < 4) return false;
                unsigned code = 0;
                for (int i = 0; i < 4; ++i) {
                    const char h = *p++;
                    code <<= 4;
                    if (h >= '0' && h <= '9') code |= static_cast<unsigned>(h - '0');
                    else if (h >= 'a' && h <= 'f') code |= static_cast<unsigned>(h - 'a' + 10);
                    else if (h >= 'A' && h <= 'F') code |= static_cast<unsigned>(h - 'A' + 10);
                    else return false;
                }
                // Keys/values in this protocol are ASCII; keep a placeholder for non-ASCII escapes.
                out.push_back(code < 0x80 ? static_cast<char>(code) : '?');
                break;
            }
            default: return false;
            }
        } else {
            out.push_back(static_cast<char>(c));
        }
    }
    return false;
}

bool ParseJsonValueAt(const char*& p, const char* end, JVal& out) {
    p = SkipWs(p, end);
    if (p >= end) return false;
    if (*p == '"') {
        out.kind = JVal::Kind::String;
        return ParseJsonStringAt(p, end, out.str);
    }
    if (*p == 't' && end - p >= 4 && std::memcmp(p, "true", 4) == 0) {
        p += 4; out.kind = JVal::Kind::Bool; out.b = true; return true;
    }
    if (*p == 'f' && end - p >= 5 && std::memcmp(p, "false", 5) == 0) {
        p += 5; out.kind = JVal::Kind::Bool; out.b = false; return true;
    }
    if (*p == 'n' && end - p >= 4 && std::memcmp(p, "null", 4) == 0) {
        p += 4; out.kind = JVal::Kind::Null; return true;
    }
    if (*p == '-' || (*p >= '0' && *p <= '9')) {
        char* stop = nullptr;
        const double v = std::strtod(p, &stop);
        if (stop == p || !std::isfinite(v) || stop > end) return false;
        p = stop;
        out.kind = JVal::Kind::Number;
        out.num = v;
        return true;
    }
    return false;   // arrays/nested objects are not accepted
}

bool ParseFlatObject(const std::string& body, std::map<std::string, JVal>& out, std::string& err) {
    out.clear();
    const char* p = body.c_str();
    const char* end = p + body.size();
    p = SkipWs(p, end);
    if (p >= end || *p != '{') { err = "body must be a JSON object"; return false; }
    ++p;
    p = SkipWs(p, end);
    if (p < end && *p == '}') {
        ++p;
        p = SkipWs(p, end);
        if (p != end) { err = "trailing data after JSON object"; return false; }
        return true;
    }
    for (;;) {
        p = SkipWs(p, end);
        std::string key;
        if (!ParseJsonStringAt(p, end, key)) { err = "invalid object key"; return false; }
        p = SkipWs(p, end);
        if (p >= end || *p != ':') { err = "expected ':' after key"; return false; }
        ++p;
        JVal v;
        if (!ParseJsonValueAt(p, end, v)) { err = "invalid value for field: " + key; return false; }
        out[key] = std::move(v);
        p = SkipWs(p, end);
        if (p >= end) { err = "unterminated JSON object"; return false; }
        if (*p == ',') { ++p; continue; }
        if (*p == '}') { ++p; break; }
        err = "expected ',' or '}' in JSON object";
        return false;
    }
    p = SkipWs(p, end);
    if (p != end) { err = "trailing data after JSON object"; return false; }
    return true;
}

struct TouchWire {
    std::string type;
    uint64_t seq = 0;
    std::string mode;
    std::string action;
    double x = 0.0;
    double y = 0.0;
};

bool GetNum(const std::map<std::string, JVal>& m, const char* key, double& out, std::string& err) {
    const auto it = m.find(key);
    if (it == m.end() || it->second.kind != JVal::Kind::Number) {
        err = std::string("missing/non-number field: ") + key;
        return false;
    }
    out = it->second.num;
    return true;
}

bool GetStr(const std::map<std::string, JVal>& m, const char* key, std::string& out, std::string& err) {
    const auto it = m.find(key);
    if (it == m.end() || it->second.kind != JVal::Kind::String) {
        err = std::string("missing/non-string field: ") + key;
        return false;
    }
    out = it->second.str;
    return true;
}

bool ParseTouchWire(const std::string& text, TouchWire& out, std::string& err) {
    out = TouchWire{};
    std::map<std::string, JVal> m;
    if (!ParseFlatObject(text, m, err)) return false;
    double v = 0.0, seq = 0.0;
    if (!GetNum(m, "v", v, err) || std::fabs(v - 1.0) > 1e-9) { err = "unsupported v"; return false; }
    if (!GetStr(m, "type", out.type, err)) return false;
    if (!GetNum(m, "seq", seq, err) || !(seq >= 1.0) || seq > 9.0e15 ||
        std::floor(seq) != seq) {
        err = "bad seq";
        return false;
    }
    out.seq = static_cast<uint64_t>(seq);
    if (out.type == "mode") {
        if (!GetStr(m, "mode", out.mode, err)) return false;
        return true;
    }
    if (out.type == "pointer") {
        if (!GetStr(m, "action", out.action, err)) return false;
        if (out.action != "down" && out.action != "move" && out.action != "up") {
            err = "bad action";
            return false;
        }
        if (!GetNum(m, "x", out.x, err) || !GetNum(m, "y", out.y, err)) return false;
        if (!std::isfinite(out.x) || !std::isfinite(out.y)) { err = "non-finite xy"; return false; }
        return true;
    }
    err = "unknown type";
    return false;
}

bool ParseMode(const std::string& s, TouchWsMode& out) {
    if (s == "auto") { out = TouchWsMode::Auto; return true; }
    if (s == "touch") { out = TouchWsMode::Touch; return true; }
    if (s == "mouse") { out = TouchWsMode::Mouse; return true; }
    return false;
}

const char* ModeName(TouchWsMode m) {
    switch (m) {
    case TouchWsMode::Touch: return "touch";
    case TouchWsMode::Mouse: return "mouse";
    default: return "auto";
    }
}

std::string ModeAck(uint64_t seq, const std::string& reqMode, const char* effective, bool ok, const char* err) {
    std::ostringstream o;
    o << "{\"v\":1,\"type\":\"mode_ack\",\"seq\":" << seq << ",\"ok\":" << (ok ? "true" : "false")
      << ",\"mode\":\"";
    // Requested modes are from the fixed set; invalid ones are echoed only if simple ASCII.
    for (unsigned char c : reqMode) {
        if (c == '"' || c == '\\') o << '\\';
        if (c >= 0x20) o << static_cast<char>(c);
    }
    o << "\",\"effective\":\"" << effective << "\"";
    if (!ok && err && *err) o << ",\"err\":\"" << err << "\"";
    o << "}";
    return o.str();
}

std::string Lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string Trim(std::string s) {
    size_t a = 0, b = s.size();
    while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) --b;
    return s.substr(a, b - a);
}

std::string HttpHeader(const std::string& head, const std::string& nameLower) {
    size_t pos = head.find("\r\n");
    if (pos == std::string::npos) return {};
    pos += 2;
    while (pos < head.size()) {
        const size_t end = head.find("\r\n", pos);
        if (end == std::string::npos || end == pos) break;
        const std::string line = head.substr(pos, end - pos);
        const size_t colon = line.find(':');
        if (colon != std::string::npos) {
            if (Lower(Trim(line.substr(0, colon))) == nameLower) return Trim(line.substr(colon + 1));
        }
        pos = end + 2;
    }
    return {};
}

void SendAll(SOCKET s, const std::string& data) {
    size_t off = 0;
    while (off < data.size()) {
        const int n = ::send(s, data.data() + off, static_cast<int>(data.size() - off), 0);
        if (n <= 0) break;
        off += static_cast<size_t>(n);
    }
}

void WsSendFrame(SOCKET s, uint8_t opcode, const std::string& payload) {
    std::string h;
    h.push_back(static_cast<char>(0x80u | opcode));
    const size_t n = payload.size();
    if (n < 126) {
        h.push_back(static_cast<char>(n));
    } else if (n <= 0xFFFFu) {
        h.push_back(static_cast<char>(126));
        h.push_back(static_cast<char>((n >> 8) & 0xFF));
        h.push_back(static_cast<char>(n & 0xFF));
    } else {
        h.push_back(static_cast<char>(127));
        for (int i = 7; i >= 0; --i) h.push_back(static_cast<char>((static_cast<uint64_t>(n) >> (8 * i)) & 0xFF));
    }
    SendAll(s, h + payload);
}

void WsSendText(SOCKET s, const std::string& text) { WsSendFrame(s, 0x1, text); }
void WsSendPong(SOCKET s, const std::string& payload) { WsSendFrame(s, 0xA, payload); }

bool FillRandomMask(unsigned char mask[4]) {
    // 只需要掩码不可预测性不高；用进程/线程/计数混合即可满足 RFC 的“随机”精神。
    static std::atomic<uint32_t> counter{1};
    const uint32_t v = static_cast<uint32_t>(GetTickCount64()) ^
                       (static_cast<uint32_t>(GetCurrentThreadId()) << 16) ^
                       (counter.fetch_add(0x9E3779B9u));
    mask[0] = static_cast<unsigned char>(v);
    mask[1] = static_cast<unsigned char>(v >> 8);
    mask[2] = static_cast<unsigned char>(v >> 16);
    mask[3] = static_cast<unsigned char>(v >> 24);
    return true;
}

// Selftest client helper: send one masked text frame (client -> server).
void ClientSendText(SOCKET s, const std::string& payload) {
    std::string h;
    h.push_back(static_cast<char>(0x81));
    const size_t n = payload.size();
    if (n < 126) {
        h.push_back(static_cast<char>(0x80 | n));
    } else {
        h.push_back(static_cast<char>(0x80 | 126));
        h.push_back(static_cast<char>((n >> 8) & 0xFF));
        h.push_back(static_cast<char>(n & 0xFF));
    }
    unsigned char mask[4]{};
    FillRandomMask(mask);
    h.append(reinterpret_cast<const char*>(mask), 4);
    std::string masked = payload;
    for (size_t i = 0; i < masked.size(); ++i) masked[i] = static_cast<char>(masked[i] ^ mask[i % 4]);
    SendAll(s, h + masked);
}

}  // namespace

TouchWsBridge::~TouchWsBridge() { Stop(); }

bool TouchWsBridge::Start(uint16_t port) {
    if (running_.load()) return true;
    port_ = port;
    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return false;
    SOCKET ls = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (ls == INVALID_SOCKET) { WSACleanup(); return false; }
    BOOL yes = TRUE;
    ::setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&yes), sizeof(yes));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port_);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (::bind(ls, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == SOCKET_ERROR ||
        ::listen(ls, 8) == SOCKET_ERROR) {
        ::closesocket(ls);
        WSACleanup();
        return false;
    }
    if (port_ == 0) {
        sockaddr_in bound{};
        int blen = sizeof(bound);
        if (::getsockname(ls, reinterpret_cast<sockaddr*>(&bound), &blen) == 0) port_ = ntohs(bound.sin_port);
    }
    listenSock_ = static_cast<uintptr_t>(ls);
    stop_.store(false);
    running_.store(true);
    thread_ = std::thread([this]() { ThreadMain(); });
    return true;
}

void TouchWsBridge::Stop() {
    if (!running_.load()) return;
    stop_.store(true);
    if (thread_.joinable()) thread_.join();
    if (listenSock_ != ~uintptr_t{0}) {
        ::closesocket(static_cast<SOCKET>(listenSock_));
        listenSock_ = ~uintptr_t{0};
    }
    activeConn_.store(0);
    modeReceived_.store(false);
    {
        std::lock_guard<std::mutex> lk(qMutex_);
        queue_.clear();
    }
    WSACleanup();
    running_.store(false);
}

bool TouchWsBridge::PopEvent(TouchWsEvent& out) {
    std::lock_guard<std::mutex> lk(qMutex_);
    if (queue_.empty()) return false;
    out = queue_.front();
    queue_.pop_front();
    return true;
}

void TouchWsBridge::ThreadMain() {
    const SOCKET ls = static_cast<SOCKET>(listenSock_);
    SOCKET client = INVALID_SOCKET;
    uint64_t nextConn = 1;
    uint64_t connId = 0;
    uint64_t lastSeq = 0;
    bool handshaked = false;
    bool modeLocal = false;
    std::string httpBuf, wsBuf, frag;
    uint8_t fragOp = 0;
    bool fragActive = false;

    auto clearSession = [&](bool bumpEpoch) {
        if (bumpEpoch) epoch_.fetch_add(1);
        {
            std::lock_guard<std::mutex> lk(qMutex_);
            queue_.clear();
        }
        activeConn_.store(0);
        modeReceived_.store(false);
        requestedMode_.store(static_cast<int>(TouchWsMode::Touch));
        effectiveMode_.store(static_cast<int>(TouchWsMode::Touch));
    };

    auto closeClient = [&](bool bumpEpoch) {
        if (client != INVALID_SOCKET) {
            ::closesocket(client);
            client = INVALID_SOCKET;
        }
        httpBuf.clear(); wsBuf.clear(); frag.clear(); fragActive = false;
        handshaked = false;
        connId = 0; lastSeq = 0; modeLocal = false;
        clearSession(bumpEpoch);
    };

    auto sendModeAck = [&](uint64_t seq, const std::string& reqMode, bool ok, const char* err) {
        if (client == INVALID_SOCKET) return;
        WsSendText(client, ModeAck(seq, reqMode, ModeName(
            static_cast<TouchWsMode>(effectiveMode_.load())), ok, err));
    };

    auto handleText = [&](const std::string& text) {
        TouchWire m;
        std::string err;
        if (!ParseTouchWire(text, m, err)) {
            Logf(L"[touch-ws] drop conn=%llu invalid message: %hs", connId, err.c_str());
            return;
        }
        if (m.seq <= lastSeq) {
            Logf(L"[touch-ws] drop conn=%llu stale/dup seq=%llu last=%llu", connId, m.seq, lastSeq);
            return;
        }
        if (m.type == "mode") {
            lastSeq = m.seq;
            TouchWsMode mode{};
            if (!ParseMode(m.mode, mode)) {
                sendModeAck(m.seq, m.mode, false, "bad_mode");
                Logf(L"[touch-ws] conn=%llu bad mode seq=%llu", connId, m.seq);
                return;
            }
            // 切模式：旧模式残留消息全部失效；渲染线程靠 epoch 变化取消活动手势。
            const uint32_t e = epoch_.fetch_add(1) + 1;
            {
                std::lock_guard<std::mutex> lk(qMutex_);
                queue_.clear();
            }
            const TouchWsMode eff = (mode == TouchWsMode::Mouse) ? TouchWsMode::Mouse : TouchWsMode::Touch;
            requestedMode_.store(static_cast<int>(mode));
            effectiveMode_.store(static_cast<int>(eff));
            modeReceived_.store(true);
            modeLocal = true;
            sendModeAck(m.seq, m.mode, true, "");
            Logf(L"[touch-ws] conn=%llu mode=%hs effective=%hs seq=%llu epoch=%u",
                 connId, ModeName(mode), ModeName(eff), m.seq, e);
            return;
        }

        // pointer
        if (!modeLocal || !handshaked) return;
        lastSeq = m.seq;
        if (requestedMode_.load() == static_cast<int>(TouchWsMode::Mouse)) return; // mouse：丢弃 pointer
        TouchWsAction action;
        if (m.action == "down") action = TouchWsAction::Down;
        else if (m.action == "move") action = TouchWsAction::Move;
        else if (m.action == "up") action = TouchWsAction::Up;
        else return;
        const float x = static_cast<float>(std::clamp(m.x, 0.0, 1.0));
        const float y = static_cast<float>(std::clamp(m.y, 0.0, 1.0));
        if (action != TouchWsAction::Move) {
            Logf(L"[touch-ws] conn=%llu pointer=%hs seq=%llu xy=(%.3f,%.3f)",
                 connId, m.action.c_str(), m.seq, x, y);
        }
        const uint32_t epoch = epoch_.load();
        std::lock_guard<std::mutex> lk(qMutex_);
        if (action == TouchWsAction::Move) {
            // 只保留最新 move（旧 move 过时），down/up 永不合并。
            for (auto it = queue_.begin(); it != queue_.end();) {
                if (it->action == TouchWsAction::Move) it = queue_.erase(it);
                else ++it;
            }
        }
        while (queue_.size() >= 256) {
            bool dropped = false;
            for (auto it = queue_.begin(); it != queue_.end(); ++it) {
                if (it->action == TouchWsAction::Move) { queue_.erase(it); dropped = true; break; }
            }
            if (!dropped) break;
        }
        if (queue_.size() < 256) queue_.push_back(TouchWsEvent{connId, m.seq, epoch, action, x, y});
    };

    auto processWsBuffer = [&]() -> bool {
        for (;;) {
            if (wsBuf.size() < 2) return true;
            const uint8_t b0 = static_cast<uint8_t>(wsBuf[0]);
            const uint8_t b1 = static_cast<uint8_t>(wsBuf[1]);
            const bool fin = (b0 & 0x80) != 0;
            const uint8_t op = b0 & 0x0F;
            const bool masked = (b1 & 0x80) != 0;
            uint64_t len = b1 & 0x7F;
            size_t off = 2;
            if (len == 126) {
                if (wsBuf.size() < 4) return true;
                len = (static_cast<uint64_t>(static_cast<uint8_t>(wsBuf[2])) << 8) |
                      static_cast<uint8_t>(wsBuf[3]);
                off = 4;
            } else if (len == 127) {
                if (wsBuf.size() < 10) return true;
                len = 0;
                for (int i = 0; i < 8; ++i) len = (len << 8) | static_cast<uint8_t>(wsBuf[2 + i]);
                off = 10;
            }
            if (!masked || len > 65536 || wsBuf.size() < off + 4 + len) {
                if (!masked || len > 65536) return false;
                return true;
            }
            const unsigned char* mask = reinterpret_cast<const unsigned char*>(wsBuf.data() + off);
            std::string payload = wsBuf.substr(off + 4, static_cast<size_t>(len));
            for (size_t i = 0; i < payload.size(); ++i) payload[i] = static_cast<char>(payload[i] ^ mask[i % 4]);
            wsBuf.erase(0, off + 4 + static_cast<size_t>(len));
            if (op == 0x8) {                     // close
                WsSendFrame(client, 0x8, payload.substr(0, std::min<size_t>(2, payload.size())));
                return false;
            }
            if (op == 0x9) { WsSendPong(client, payload); continue; }
            if (op == 0xA) continue;
            if (op == 0x1) {
                if (fragActive) return false;
                if (fin) handleText(payload);
                else { frag = std::move(payload); fragOp = op; fragActive = true; }
                continue;
            }
            if (op == 0x0) {
                if (!fragActive) return false;
                frag += payload;
                if (frag.size() > 8192) return false;
                if (fin) {
                    const bool isText = fragOp == 0x1;
                    std::string msg = std::move(frag);
                    frag.clear();
                    fragActive = false;
                    if (isText) handleText(msg);
                }
                continue;
            }
            return false;
        }
    };

    while (!stop_.load()) {
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(ls, &rfds);
        if (client != INVALID_SOCKET) FD_SET(client, &rfds);
        timeval tv{0, 100000};
        const int sel = ::select(0, &rfds, nullptr, nullptr, &tv);
        if (sel <= 0) continue;

        if (FD_ISSET(ls, &rfds)) {
            sockaddr_in from{};
            int flen = sizeof(from);
            SOCKET cs = ::accept(ls, reinterpret_cast<sockaddr*>(&from), &flen);
            if (cs == INVALID_SOCKET) continue;
            // 新连接取代旧连接：旧会话立即失效，重连后 seq 从头开始。
            if (client != INVALID_SOCKET) {
                Logf(L"[touch-ws] replacing old conn=%llu", connId);
                closeClient(false);
            }
            epoch_.fetch_add(1);
            {
                std::lock_guard<std::mutex> lk(qMutex_);
                queue_.clear();
            }
            activeConn_.store(0);
            modeReceived_.store(false);
            requestedMode_.store(static_cast<int>(TouchWsMode::Touch));
            effectiveMode_.store(static_cast<int>(TouchWsMode::Touch));
            client = cs;
            connId = nextConn++;
            lastSeq = 0;
            modeLocal = false;
            handshaked = false;
            httpBuf.clear(); wsBuf.clear(); frag.clear(); fragActive = false;
            Logf(L"[touch-ws] accepted conn=%llu", connId);
            continue;
        }

        if (client != INVALID_SOCKET && FD_ISSET(client, &rfds)) {
            char buf[4096];
            const int n = ::recv(client, buf, sizeof(buf), 0);
            if (n <= 0) {
                Logf(L"[touch-ws] closed conn=%llu err=%d", connId, WSAGetLastError());
                closeClient(true);
                continue;
            }
            if (!handshaked) {
                httpBuf.append(buf, n);
                const size_t hdrEnd = httpBuf.find("\r\n\r\n");
                if (hdrEnd == std::string::npos) {
                    if (httpBuf.size() > 16384) closeClient(true);
                    continue;
                }
                const std::string head = httpBuf.substr(0, hdrEnd + 4);
                wsBuf = httpBuf.substr(hdrEnd + 4);
                httpBuf.clear();
                const bool isWs = head.rfind("GET /ws", 0) == 0;
                const std::string key = HttpHeader(head, "sec-websocket-key");
                const std::string upg = Lower(HttpHeader(head, "upgrade"));
                const std::string ver = HttpHeader(head, "sec-websocket-version");
                if (!isWs || key.empty() || upg.find("websocket") == std::string::npos ||
                    (!ver.empty() && ver != "13")) {
                    SendAll(client, "HTTP/1.1 400 Bad Request\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
                    Logf(L"[touch-ws] handshake rejected conn=%llu", connId);
                    closeClient(true);
                    continue;
                }
                const std::string accept = MakeAcceptKey(key);
                SendAll(client,
                        "HTTP/1.1 101 Switching Protocols\r\n"
                        "Upgrade: websocket\r\n"
                        "Connection: Upgrade\r\n"
                        "Sec-WebSocket-Accept: " + accept + "\r\n\r\n");
                handshaked = true;
                activeConn_.store(connId);
                Logf(L"[touch-ws] handshake ok conn=%llu", connId);
                if (!processWsBuffer()) closeClient(true);
                continue;
            }
            wsBuf.append(buf, static_cast<size_t>(n));
            if (wsBuf.size() > 131072 || !processWsBuffer()) closeClient(true);
        }
    }

    if (client != INVALID_SOCKET) ::closesocket(client);
    activeConn_.store(0);
    modeReceived_.store(false);
}

bool RunTouchWsSelfTest() {
    bool ok = true;
    auto check = [&](bool cond, const char* name) {
        Logf(L"[touch-ws] selftest %s %hs", cond ? L"PASS" : L"FAIL", name);
        if (!cond) ok = false;
    };
    check(Base64(reinterpret_cast<const unsigned char*>("Man"), 3) == "TWFu", "base64_man");
    check(Base64(reinterpret_cast<const unsigned char*>("M"), 1) == "TQ==", "base64_pad");
    check(MakeAcceptKey("dGhlIHNhbXBsZSBub25jZQ==") == "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=",
          "rfc6455_accept_key");

    TouchWire m;
    std::string err;
    check(ParseTouchWire("{\"v\":1,\"type\":\"mode\",\"seq\":1,\"mode\":\"touch\"}", m, err) &&
          m.type == "mode" && m.seq == 1 && m.mode == "touch", "parse_mode");
    check(ParseTouchWire("{\"v\":1,\"type\":\"pointer\",\"seq\":2,\"action\":\"down\",\"x\":0.5123,\"y\":0.4381}", m, err) &&
          m.type == "pointer" && m.action == "down" && std::fabs(m.x - 0.5123) < 1e-9, "parse_pointer");
    check(!ParseTouchWire("{\"v\":1,\"type\":\"pointer\",\"seq\":3,\"action\":\"bogus\",\"x\":0.5,\"y\":0.5}", m, err),
          "reject_bad_action");
    check(!ParseTouchWire("{\"v\":1,\"type\":\"pointer\",\"seq\":0,\"action\":\"down\",\"x\":0.5,\"y\":0.5}", m, err),
          "reject_bad_seq");
    check(!ParseTouchWire("not json", m, err), "reject_non_json");
    check(std::string(ModeName(TouchWsMode::Mouse)) == "mouse", "mode_name");
    Logf(L"[touch-ws] selftest %s", ok ? L"PASS" : L"FAIL");
    return ok;
}

}  // namespace ps
