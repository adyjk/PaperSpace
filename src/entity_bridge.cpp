// 本机回环 HTTP 控制端：只做轻量解析，不引入第三方库。
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include "entity_bridge.h"
#include "common.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iomanip>
#include <initializer_list>
#include <limits>
#include <map>
#include <sstream>

namespace ps {

const wchar_t* EntityOwnerName(EntityOwner o) {
    switch (o) {
    case EntityOwner::Local: return L"local";
    case EntityOwner::Cloud: return L"cloud";
    default:                 return L"none";
    }
}

const wchar_t* EntityPhaseName(EntityPhase p) {
    switch (p) {
    case EntityPhase::Moving:  return L"moving";
    case EntityPhase::Aiming:  return L"aiming";
    case EntityPhase::Acting:  return L"acting";
    case EntityPhase::Blocked: return L"blocked";
    case EntityPhase::Paused:  return L"paused";
    default:                   return L"idle";
    }
}

namespace {

std::string W2U(const std::wstring& w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string s(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}

std::string JsonEsc(const std::string& s) {
    std::string o;
    o.reserve(s.size() + 8);
    for (unsigned char c : s) {
        switch (c) {
        case '"':  o += "\\\""; break;
        case '\\': o += "\\\\"; break;
        case '\n': o += "\\n"; break;
        case '\r': o += "\\r"; break;
        case '\t': o += "\\t"; break;
        default:
            if (c < 0x20) {
                char buf[8];
                std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(c));
                o += buf;
            } else {
                o += static_cast<char>(c);
            }
        }
    }
    return o;
}

std::string JsonEscW(const std::wstring& w) { return JsonEsc(W2U(w)); }

// --- 极简 JSON 取值（只认扁平对象里的字符串/数字/布尔） ---
const char* SkipWs(const char* p, const char* end) {
    while (p < end && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) ++p;
    return p;
}

const char* FindKey(const std::string& body, const char* key) {
    const std::string pat = std::string("\"") + key + "\"";
    size_t pos = 0;
    while ((pos = body.find(pat, pos)) != std::string::npos) {
        size_t q = body.find(':', pos + pat.size());
        if (q == std::string::npos) return nullptr;
        return body.c_str() + q + 1;
    }
    return nullptr;
}

bool JsonNumber(const std::string& body, const char* key, double& out) {
    const char* p = FindKey(body, key);
    if (!p) return false;
    const char* end = body.c_str() + body.size();
    p = SkipWs(p, end);
    if (p >= end) return false;
    char* stop = nullptr;
    const double v = std::strtod(p, &stop);
    if (stop == p) return false;
    out = v;
    return true;
}

bool JsonString(const std::string& body, const char* key, std::string& out) {
    const char* p = FindKey(body, key);
    if (!p) return false;
    const char* end = body.c_str() + body.size();
    p = SkipWs(p, end);
    if (p >= end || *p != '"') return false;
    ++p;
    out.clear();
    while (p < end && *p != '"') {
        if (*p == '\\' && p + 1 < end) {
            ++p;
            switch (*p) {
            case 'n': out += '\n'; break;
            case 'r': out += '\r'; break;
            case 't': out += '\t'; break;
            default: out += *p; break;
            }
        } else {
            out += *p;
        }
        ++p;
    }
    return p < end;
}

// --- /touch/* 用的严格扁平 JSON 对象解析：只接受 {"key": number|string|bool|null} ---
struct JValue {
    enum class Kind { Number, String, Bool, Null };
    Kind        kind = Kind::Null;
    double      num = 0.0;
    std::string str;
    bool        b = false;
};

bool ParseJsonStringAt(const char*& p, const char* end, std::string& out) {
    if (p >= end || *p != '"') return false;
    ++p;
    out.clear();
    while (p < end) {
        const unsigned char c = static_cast<unsigned char>(*p++);
        if (c == '"') return true;
        if (c < 0x20) return false;
        if (c != '\\') { out.push_back(static_cast<char>(c)); continue; }
        if (p >= end) return false;
        const char e = *p++;
        switch (e) {
        case '"':  out.push_back('"');  break;
        case '\\': out.push_back('\\'); break;
        case '/':  out.push_back('/');  break;
        case 'b':  out.push_back('\b'); break;
        case 'f':  out.push_back('\f'); break;
        case 'n':  out.push_back('\n'); break;
        case 'r':  out.push_back('\r'); break;
        case 't':  out.push_back('\t'); break;
        case 'u': {
            if (end - p < 4) return false;
            unsigned cp = 0;
            for (int i = 0; i < 4; ++i) {
                const char h = p[i];
                cp <<= 4;
                if (h >= '0' && h <= '9') cp |= static_cast<unsigned>(h - '0');
                else if (h >= 'a' && h <= 'f') cp |= static_cast<unsigned>(h - 'a' + 10);
                else if (h >= 'A' && h <= 'F') cp |= static_cast<unsigned>(h - 'A' + 10);
                else return false;
            }
            p += 4;
            if (cp < 0x80) {
                out.push_back(static_cast<char>(cp));
            } else if (cp < 0x800) {
                out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
                out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
            } else {
                out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
                out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
                out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
            }
            break;
        }
        default: return false;
        }
    }
    return false;
}

bool ParseJsonValueAt(const char*& p, const char* end, JValue& out) {
    p = SkipWs(p, end);
    if (p >= end) return false;
    if (*p == '"') {
        out.kind = JValue::Kind::String;
        return ParseJsonStringAt(p, end, out.str);
    }
    if (end - p >= 4 && std::memcmp(p, "true", 4) == 0) {
        out.kind = JValue::Kind::Bool; out.b = true; p += 4; return true;
    }
    if (end - p >= 5 && std::memcmp(p, "false", 5) == 0) {
        out.kind = JValue::Kind::Bool; out.b = false; p += 5; return true;
    }
    if (end - p >= 4 && std::memcmp(p, "null", 4) == 0) {
        out.kind = JValue::Kind::Null; p += 4; return true;
    }
    if (*p == '-' || (*p >= '0' && *p <= '9')) {
        char* stop = nullptr;
        const double v = std::strtod(p, &stop);
        if (stop == p || !std::isfinite(v)) return false;
        // strtod 可能越过 end 读入字符串结尾 NUL，但 body 以 NUL 结尾，解析仍受其约束。
        p = stop;
        out.kind = JValue::Kind::Number;
        out.num = v;
        return true;
    }
    return false;   // 不接受数组/嵌套对象（/touch/* 请求体都是扁平对象）
}

bool ParseFlatObject(const std::string& body, std::map<std::string, JValue>& out, std::string& err) {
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
        JValue v;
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

bool OnlyKeys(const std::map<std::string, JValue>& m, std::initializer_list<const char*> allowed, std::string& err) {
    for (const auto& kv : m) {
        bool ok = false;
        for (const char* a : allowed) {
            if (kv.first == a) { ok = true; break; }
        }
        if (!ok) { err = "unknown field: " + kv.first; return false; }
    }
    return true;
}

bool GetNumberField(const std::map<std::string, JValue>& m, const char* key, double& out,
                    bool required, std::string& err) {
    const auto it = m.find(key);
    if (it == m.end()) {
        if (required) { err = std::string("missing field: ") + key; return false; }
        return true;
    }
    if (it->second.kind != JValue::Kind::Number) { err = std::string("field must be a number: ") + key; return false; }
    out = it->second.num;
    return true;
}

bool GetStringField(const std::map<std::string, JValue>& m, const char* key, std::string& out, std::string& err) {
    const auto it = m.find(key);
    if (it == m.end()) { err = std::string("missing field: ") + key; return false; }
    if (it->second.kind != JValue::Kind::String) { err = std::string("field must be a string: ") + key; return false; }
    out = it->second.str;
    return true;
}

void SendAll(SOCKET s, const std::string& data) {
    size_t off = 0;
    while (off < data.size()) {
        const int n = ::send(s, data.data() + off, static_cast<int>(data.size() - off), 0);
        if (n <= 0) break;
        off += static_cast<size_t>(n);
    }
}

void SendResponse(SOCKET s, int code, const char* reason, const std::string& body, bool headOnly = false) {
    std::ostringstream o;
    o << "HTTP/1.1 " << code << " " << reason << "\r\n"
      << "Content-Type: application/json; charset=utf-8\r\n"
      << "Content-Length: " << body.size() << "\r\n"
      << "Access-Control-Allow-Origin: *\r\n"
      << "Access-Control-Allow-Methods: GET, POST, OPTIONS\r\n"
      << "Access-Control-Allow-Headers: Content-Type\r\n"
      << "Cache-Control: no-store\r\n"
      << "Connection: close\r\n\r\n";
    if (!headOnly) o << body;
    SendAll(s, o.str());
}

}  // namespace

bool EntityBridge::Start(uint16_t port) {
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
        ::listen(ls, 16) == SOCKET_ERROR) {
        ::closesocket(ls);
        WSACleanup();
        return false;
    }
    if (port_ == 0) {
        // 自测用：让系统分配临时端口，再把真实端口读回来。
        sockaddr_in bound{};
        int blen = sizeof(bound);
        if (::getsockname(ls, reinterpret_cast<sockaddr*>(&bound), &blen) == 0) {
            port_ = ntohs(bound.sin_port);
        }
    }
    listenSock_ = static_cast<uintptr_t>(ls);
    stop_.store(false);
    running_.store(true);
    thread_ = std::thread([this]() { ServerLoop(); });
    return true;
}

void EntityBridge::Stop() {
    if (!running_.load()) return;
    stop_.store(true);
    if (thread_.joinable()) thread_.join();
    if (listenSock_ != ~uintptr_t{0}) {
        ::closesocket(static_cast<SOCKET>(listenSock_));
        listenSock_ = ~uintptr_t{0};
    }
    WSACleanup();
    running_.store(false);
}

void EntityBridge::ServerLoop() {
    SOCKET ls = static_cast<SOCKET>(listenSock_);
    while (!stop_.load()) {
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(ls, &rfds);
        timeval tv{0, 150000};   // 150 ms，保证 Stop() 能及时退出
        const int sel = ::select(0, &rfds, nullptr, nullptr, &tv);
        if (sel <= 0) continue;
        if (!FD_ISSET(ls, &rfds)) continue;
        sockaddr_in from{};
        int flen = sizeof(from);
        SOCKET cs = ::accept(ls, reinterpret_cast<sockaddr*>(&from), &flen);
        if (cs == INVALID_SOCKET) continue;
        HandleClient(static_cast<uintptr_t>(cs));
        ::closesocket(cs);
    }
}

void EntityBridge::Push(EntityCommand cmd) {
    std::lock_guard<std::mutex> lock(cmdMtx_);
    cmds_.push(cmd);
}

bool EntityBridge::PopCommand(EntityCommand& out) {
    std::lock_guard<std::mutex> lock(cmdMtx_);
    if (cmds_.empty()) return false;
    out = cmds_.front();
    cmds_.pop();
    return true;
}

void EntityBridge::PushTouch(TouchCommand cmd) {
    std::lock_guard<std::mutex> lock(touchCmdMtx_);
    touchCmds_.push(std::move(cmd));
}

bool EntityBridge::PopTouchCommand(TouchCommand& out) {
    std::lock_guard<std::mutex> lock(touchCmdMtx_);
    if (touchCmds_.empty()) return false;
    out = touchCmds_.front();
    touchCmds_.pop();
    return true;
}

void EntityBridge::PublishTouch(const TouchState& state) {
    std::lock_guard<std::mutex> lock(touchStateMtx_);
    touchSnap_ = state;
    if (touchSnap_.w < 1) touchSnap_.w = 1;
    if (touchSnap_.h < 1) touchSnap_.h = 1;
}

EntityBridge::TouchParse EntityBridge::ParseTouchRequest(const std::string& path, const std::string& body,
                                                        TouchCommand& out, std::string& err) {
    err.clear();
    if (path.rfind("/touch/", 0) != 0) return TouchParse::NotTouch;
    const bool isLook = path == "/touch/look";
    const bool isMove = path == "/touch/move";
    const bool isPointer = path == "/touch/pointer";
    const bool isButton = path == "/touch/button";
    const bool isBack = path == "/touch/back";
    if (!isLook && !isMove && !isPointer && !isButton && !isBack) {
        err = "unknown touch action";
        return TouchParse::Bad;
    }

    out = TouchCommand{};
    std::map<std::string, JValue> m;
    const char* b = body.c_str();
    const char* e = b + body.size();
    b = SkipWs(b, e);
    if (b == e) {
        if (isBack) { out.type = TouchCommand::Type::Back; return TouchParse::Ok; }
        err = "empty body";
        return TouchParse::Bad;
    }
    if (!ParseFlatObject(body, m, err)) return TouchParse::Bad;

    if (isLook) {
        if (!OnlyKeys(m, {"dx", "dy"}, err)) return TouchParse::Bad;
        double dx = 0.0, dy = 0.0;
        if (!GetNumberField(m, "dx", dx, true, err) || !GetNumberField(m, "dy", dy, true, err)) return TouchParse::Bad;
        out.type = TouchCommand::Type::Look;
        out.dx = static_cast<float>(dx);
        out.dy = static_cast<float>(dy);
        return TouchParse::Ok;
    }
    if (isMove) {
        if (!OnlyKeys(m, {"forward", "right", "up", "ms"}, err)) return TouchParse::Bad;
        double f = 0.0, r = 0.0, u = 0.0, ms = 0.0;
        if (!GetNumberField(m, "forward", f, false, err) ||
            !GetNumberField(m, "right", r, false, err) ||
            !GetNumberField(m, "up", u, false, err) ||
            !GetNumberField(m, "ms", ms, false, err)) return TouchParse::Bad;
        out.type = TouchCommand::Type::Move;
        out.forward = static_cast<float>(std::clamp(f, -1.0, 1.0));
        out.right = static_cast<float>(std::clamp(r, -1.0, 1.0));
        out.up = static_cast<float>(std::clamp(u, -1.0, 1.0));
        int ims = static_cast<int>(std::llround(std::clamp(ms, 0.0, 2000.0)));
        if (ims > 0) ims = std::clamp(ims, 50, 2000);
        if (out.forward == 0.0f && out.right == 0.0f && out.up == 0.0f) ims = 0;   // 全零向量 = 提前停止
        out.ms = ims;
        return TouchParse::Ok;
    }
    if (isPointer) {
        if (!OnlyKeys(m, {"x", "y"}, err)) return TouchParse::Bad;
        double x = 0.0, y = 0.0;
        if (!GetNumberField(m, "x", x, true, err) || !GetNumberField(m, "y", y, true, err)) return TouchParse::Bad;
        out.type = TouchCommand::Type::Pointer;
        out.x = static_cast<float>(std::clamp(x, 0.0, 1.0));
        out.y = static_cast<float>(std::clamp(y, 0.0, 1.0));
        return TouchParse::Ok;
    }
    if (isButton) {
        if (!OnlyKeys(m, {"x", "y", "button", "action", "notches"}, err)) return TouchParse::Bad;
        double x = 0.0, y = 0.0;
        if (!GetNumberField(m, "x", x, true, err) || !GetNumberField(m, "y", y, true, err)) return TouchParse::Bad;
        std::string button, action;
        if (!GetStringField(m, "button", button, err) || !GetStringField(m, "action", action, err)) return TouchParse::Bad;
        for (char& c : button) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        for (char& c : action) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if (button == "left") out.button = TouchButton::Left;
        else if (button == "right") out.button = TouchButton::Right;
        else if (button == "middle") out.button = TouchButton::Middle;
        else if (button == "wheel") out.button = TouchButton::Wheel;
        else { err = "button must be left/right/middle/wheel"; return TouchParse::Bad; }
        if (action == "down") out.action = TouchAction::Down;
        else if (action == "up") out.action = TouchAction::Up;
        else if (action == "click") out.action = TouchAction::Click;
        else if (action == "wheel") out.action = TouchAction::Wheel;
        else { err = "action must be down/up/click/wheel"; return TouchParse::Bad; }
        double notches = 1.0;
        if (!GetNumberField(m, "notches", notches, false, err)) return TouchParse::Bad;
        out.type = TouchCommand::Type::Button;
        out.x = static_cast<float>(std::clamp(x, 0.0, 1.0));
        out.y = static_cast<float>(std::clamp(y, 0.0, 1.0));
        out.notches = static_cast<int>(std::clamp(std::llround(notches), -100LL, 100LL));
        return TouchParse::Ok;
    }
    // Back：不接受任何字段（{} 或空 body）。
    if (!OnlyKeys(m, {}, err)) return TouchParse::Bad;
    out.type = TouchCommand::Type::Back;
    return TouchParse::Ok;
}

void EntityBridge::HandleClient(uintptr_t sock) {
    SOCKET s = static_cast<SOCKET>(sock);
    DWORD timeout = 1200;
    ::setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout));

    std::string req;
    char buf[4096];
    size_t headerEnd = std::string::npos;
    size_t contentLen = 0;
    while (req.size() < 65536) {
        const int n = ::recv(s, buf, sizeof(buf), 0);
        if (n <= 0) break;
        req.append(buf, static_cast<size_t>(n));
        if (headerEnd == std::string::npos) {
            headerEnd = req.find("\r\n\r\n");
            if (headerEnd != std::string::npos) {
                const std::string head = req.substr(0, headerEnd);
                const std::string key = "Content-Length:";
                size_t p = head.find(key);
                if (p == std::string::npos) p = head.find("content-length:");
                if (p != std::string::npos) contentLen = static_cast<size_t>(std::atoi(head.c_str() + p + key.size()));
            }
        }
        if (headerEnd != std::string::npos && req.size() >= headerEnd + 4 + contentLen) break;
    }
    if (headerEnd == std::string::npos) {
        SendResponse(s, 400, "Bad Request", "{\"ok\":false,\"error\":\"bad request\"}");
        return;
    }

    const std::string head = req.substr(0, headerEnd);
    const size_t lineEnd = head.find("\r\n");
    const std::string line = head.substr(0, lineEnd == std::string::npos ? head.size() : lineEnd);
    std::istringstream ls(line);
    std::string method, path;
    ls >> method >> path;
    const size_t qm = path.find('?');
    if (qm != std::string::npos) path = path.substr(0, qm);
    const std::string body = req.substr(headerEnd + 4, std::min(contentLen, req.size() - headerEnd - 4));

    if (method == "OPTIONS") {
        SendResponse(s, 204, "No Content", "");
        return;
    }
    if (method == "GET" && (path == "/entity/state" || path == "/state")) {
        SendResponse(s, 200, "OK", SnapshotJson());
        return;
    }
    if (method == "GET" && path == "/touch/state") {
        SendResponse(s, 200, "OK", TouchStateJson());
        return;
    }
    if (method == "GET" && (path == "/debug/enum-trace" || path == "/enum-trace")) {
        SendResponse(s, 200, "OK", enumTrace_ ? enumTrace_() : std::string("{\"ok\":false,\"error\":\"no provider\"}"));
        return;
    }
    if (method == "GET" && (path == "/entity/health" || path == "/health")) {
        SendResponse(s, 200, "OK", "{\"ok\":true,\"service\":\"paperspace-entity\",\"port\":" + std::to_string(port_) + "}");
        return;
    }
    if (method != "POST") {
        SendResponse(s, 404, "Not Found", "{\"ok\":false,\"error\":\"not found\"}");
        return;
    }

    auto bad = [&](const char* msg) {
        SendResponse(s, 400, "Bad Request", std::string("{\"ok\":false,\"error\":\"") + msg + "\"}");
    };
    auto ok = [&]() {
        SendResponse(s, 200, "OK", "{\"ok\":true,\"queued\":true}");
    };

    // ---- /touch/*：只解析入队，立即返回；不等待渲染线程 ----
    {
        TouchCommand tcmd;
        std::string terr;
        const TouchParse tp = ParseTouchRequest(path, body, tcmd, terr);
        if (tp == TouchParse::Bad) {
            SendResponse(s, 400, "Bad Request",
                         std::string("{\"ok\":false,\"error\":\"") + JsonEsc(terr) + "\"}");
            return;
        }
        if (tp == TouchParse::Ok) {
            PushTouch(tcmd);
            SendResponse(s, 200, "OK", "{\"ok\":true,\"queued\":true}");
            return;
        }
    }

    if (path == "/entity/move" || path == "/move") {
        EntityCommand cmd;
        double dur = 0.55;
        if (JsonNumber(body, "duration", dur)) cmd.duration = static_cast<float>(std::clamp(dur, 0.05, 30.0));
        double card = -1;
        const bool hasCard = JsonNumber(body, "card", card);
        double v = 0;
        if (JsonNumber(body, "u", v)) cmd.u = static_cast<float>(v);
        if (JsonNumber(body, "v", v)) cmd.v = static_cast<float>(v);
        if (JsonNumber(body, "standoff", v)) cmd.standoff = static_cast<float>(v);
        double x = 0, y = 0, z = 0;
        const bool hasXYZ = JsonNumber(body, "x", x) && JsonNumber(body, "y", y) && JsonNumber(body, "z", z);
        if (hasXYZ) {
            cmd.type = EntityCommand::Type::MoveTo;
            cmd.x = static_cast<float>(x); cmd.y = static_cast<float>(y); cmd.z = static_cast<float>(z);
        } else if (hasCard) {
            cmd.type = EntityCommand::Type::MoveToCard;
            cmd.card = static_cast<int>(card);
        } else {
            bad("need x/y/z or card"); return;
        }
        Push(cmd);
        ok();
        return;
    }
    if (path == "/entity/aim" || path == "/aim") {
        EntityCommand cmd;
        cmd.type = EntityCommand::Type::AimCard;
        double card = -1;
        std::string hs;
        if (JsonNumber(body, "card", card)) {
            cmd.card = static_cast<int>(card);
        } else if (JsonString(body, "hwnd", hs)) {
            cmd.type = EntityCommand::Type::AimHwnd;
            cmd.hwnd = static_cast<uintptr_t>(std::strtoull(hs.c_str(), nullptr, 0));
        } else {
            bad("need card or hwnd"); return;
        }
        Push(cmd);
        ok();
        return;
    }
    if (path == "/entity/owner" || path == "/owner") {
        std::string who;
        if (!JsonString(body, "owner", who)) JsonString(body, "mode", who);
        for (char& c : who) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        EntityCommand cmd;
        cmd.type = EntityCommand::Type::SetOwner;
        if (who == "local") cmd.owner = EntityOwner::Local;
        else if (who == "cloud") cmd.owner = EntityOwner::Cloud;
        else if (who == "none") cmd.owner = EntityOwner::None;
        else { bad("owner must be local/cloud/none"); return; }
        Push(cmd);
        ok();
        return;
    }
    if (path == "/entity/press" || path == "/press") {
        EntityCommand cmd;
        cmd.type = EntityCommand::Type::Press;
        double card = -1, v = 0;
        std::string hs;
        if (JsonNumber(body, "card", card)) cmd.card = static_cast<int>(card);
        else if (JsonString(body, "hwnd", hs)) cmd.hwnd = static_cast<uintptr_t>(std::strtoull(hs.c_str(), nullptr, 0));
        if (JsonNumber(body, "u", v)) cmd.u = static_cast<float>(v);
        if (JsonNumber(body, "v", v)) cmd.v = static_cast<float>(v);
        Push(cmd);
        ok();
        return;
    }
    if (path == "/entity/release" || path == "/release") {
        EntityCommand cmd;
        cmd.type = EntityCommand::Type::Release;
        Push(cmd);
        ok();
        return;
    }
    if (path == "/entity/activate" || path == "/activate") {
        EntityCommand cmd;
        cmd.type = EntityCommand::Type::Activate;
        double card = -1, hw = 0;
        std::string hs;
        if (JsonNumber(body, "card", card)) {
            cmd.card = static_cast<int>(card);
        } else if (JsonString(body, "hwnd", hs)) {
            cmd.hwnd = static_cast<uintptr_t>(std::strtoull(hs.c_str(), nullptr, 0));
        } else if (JsonNumber(body, "hwnd", hw)) {
            cmd.hwnd = static_cast<uintptr_t>(hw);
        } else {
            bad("need card or hwnd"); return;
        }
        Push(cmd);
        ok();
        return;
    }
    if (path == "/entity/stop" || path == "/stop") {
        EntityCommand cmd;
        cmd.type = EntityCommand::Type::Stop;
        Push(cmd);
        ok();
        return;
    }
    if (path == "/entity/reset" || path == "/reset") {
        EntityCommand cmd;
        cmd.type = EntityCommand::Type::Reset;
        Push(cmd);
        ok();
        return;
    }
    SendResponse(s, 404, "Not Found", "{\"ok\":false,\"error\":\"not found\"}");
}

std::string EntityBridge::SnapshotJson() const {
    Snapshot s;
    {
        std::lock_guard<std::mutex> lock(stateMtx_);
        s = snap_;
    }
    int wallCount = 0, popupCount = 0;
    for (const auto& c : s.cards) (c.popup ? popupCount : wallCount) += 1;
    std::ostringstream o;
    o << std::fixed << std::setprecision(3);
    // wallCount / popupCount 是聚合字段：消费者别自己数 cards.length（cards 里混了浮层）
    o << "{\"ok\":true,\"wallCount\":" << wallCount << ",\"popupCount\":" << popupCount
      << ",\"seq\":" << s.seq
      << ",\"owner\":\"" << JsonEscW(EntityOwnerName(s.owner)) << "\""
      << ",\"phase\":\"" << JsonEscW(EntityPhaseName(s.phase)) << "\""
      << ",\"moving\":" << (s.moving ? "true" : "false")
      << ",\"pos\":[" << s.pos.x << "," << s.pos.y << "," << s.pos.z << "]"
      << ",\"target\":[" << s.target.x << "," << s.target.y << "," << s.target.z << "]"
      << ",\"focused_card\":" << s.focusedIndex
      << ",\"focused_hwnd\":\"0x" << std::hex << std::uppercase << static_cast<unsigned long long>(s.focusedHwnd) << std::dec << "\""
      << ",\"focused_title\":\"" << JsonEscW(s.focusedTitle) << "\""
      << ",\"cards\":[";
    for (size_t i = 0; i < s.cards.size(); ++i) {
        const auto& c = s.cards[i];
        if (i) o << ",";
        char hw[32];
        std::snprintf(hw, sizeof(hw), "0x%llX", static_cast<unsigned long long>(c.hwnd));
        o << "{\"index\":" << c.index << ",\"hwnd\":\"" << hw << "\",\"title\":\"" << JsonEscW(c.title) << "\""
          << ",\"popup\":" << (c.popup ? "true" : "false")
          << ",\"pos\":[" << c.x << "," << c.y << "," << c.z << "]}";
    }
    o << "]}";
    return o.str();
}

std::string EntityBridge::TouchStateJson() const {
    TouchState s;
    {
        std::lock_guard<std::mutex> lock(touchStateMtx_);
        s = touchSnap_;
    }
    const int w = std::max(1, s.w);
    const int h = std::max(1, s.h);
    const char* mode = "scene";
    if (s.mode == 1) mode = "ray";
    else if (s.mode == 2) mode = "settings";
    std::ostringstream o;
    o << std::fixed << std::setprecision(3);
    o << "{\"ok\":true,\"mode\":\"" << mode << "\""
      << ",\"yaw\":" << s.yawDeg
      << ",\"pitch\":" << s.pitchDeg
      << ",\"pos\":[" << s.pos[0] << "," << s.pos[1] << "," << s.pos[2] << "]"
      << ",\"w\":" << w << ",\"h\":" << h
      << ",\"ray_on_card\":" << (s.rayOnCard ? "true" : "false") << "}";
    return o.str();
}

void EntityBridge::Publish(uint64_t seq, EntityOwner owner, EntityPhase phase,
                           const DirectX::XMFLOAT3& pos, const DirectX::XMFLOAT3& target, bool moving,
                           uintptr_t focusedHwnd, int focusedIndex, const std::wstring& focusedTitle,
                           const std::vector<EntityCardRef>& cards) {
    std::lock_guard<std::mutex> lock(stateMtx_);
    snap_.seq = seq;
    snap_.owner = owner;
    snap_.phase = phase;
    snap_.pos = pos;
    snap_.target = target;
    snap_.moving = moving;
    snap_.focusedHwnd = focusedHwnd;
    snap_.focusedIndex = focusedIndex;
    snap_.focusedTitle = focusedTitle;
    snap_.cards = cards;
}

// ---------------- --touch-api-selftest ----------------
namespace {

struct SelfTestHttp {
    int         code = 0;
    std::string body;
};

bool SelfTestRequest(uint16_t port, const char* method, const std::string& path, const std::string& body,
                     SelfTestHttp& out) {
    out = SelfTestHttp{};
    SOCKET s = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return false;
    DWORD timeout = 2000;
    ::setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (::connect(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == SOCKET_ERROR) {
        ::closesocket(s);
        return false;
    }
    const std::string req = std::string(method) + " " + path + " HTTP/1.1\r\n"
                            "Host: 127.0.0.1\r\nContent-Type: application/json\r\n"
                            "Content-Length: " + std::to_string(body.size()) + "\r\n"
                            "Connection: close\r\n\r\n" + body;
    SendAll(s, req);
    std::string resp;
    char buf[4096];
    for (;;) {
        const int n = ::recv(s, buf, sizeof(buf), 0);
        if (n <= 0) break;
        resp.append(buf, static_cast<size_t>(n));
        if (resp.size() > (1u << 20)) break;
    }
    ::closesocket(s);
    const size_t lineEnd = resp.find("\r\n");
    if (lineEnd == std::string::npos) return false;
    const std::string status = resp.substr(0, lineEnd);
    const size_t sp = status.find(' ');
    if (sp == std::string::npos) return false;
    out.code = std::atoi(status.c_str() + sp + 1);
    const size_t he = resp.find("\r\n\r\n");
    if (he == std::string::npos) return false;
    out.body = resp.substr(he + 4);
    return true;
}

bool Has(const std::string& s, const char* sub) { return s.find(sub) != std::string::npos; }

}  // namespace

int RunTouchApiSelfTest() {
    int checks = 0, failures = 0;
    auto check = [&](const char* name, bool ok, const std::string& detail = {}) {
        ++checks;
        if (ok) {
            Logf(L"[touch] api-selftest PASS name=%hs", name);
        } else {
            ++failures;
            Logf(L"[touch] api-selftest FAIL name=%hs detail=%hs", name, detail.c_str());
        }
    };

    EntityBridge bridge;
    if (!bridge.Start(0) || bridge.Port() == 0) {
        Logf(L"[touch] api-selftest FAIL name=bridge-start detail=cannot bind loopback ephemeral port");
        return 1;
    }
    Logf(L"[touch] api-selftest begin port=%u", static_cast<unsigned>(bridge.Port()));
    auto http = [&](const char* method, const std::string& path, const std::string& body, SelfTestHttp& r) {
        return SelfTestRequest(bridge.Port(), method, path, body, r);
    };

    // 1) 默认状态快照字段齐全。
    {
        SelfTestHttp r;
        const bool reqOk = http("GET", "/touch/state", "", r);
        check("state_default",
              reqOk && r.code == 200 && Has(r.body, "\"ok\":true") && Has(r.body, "\"mode\":\"scene\"") &&
                  Has(r.body, "\"yaw\":") && Has(r.body, "\"pitch\":") && Has(r.body, "\"pos\":[") &&
                  Has(r.body, "\"w\":1") && Has(r.body, "\"h\":1") && Has(r.body, "\"ray_on_card\":false"),
              r.body);
    }
    // 2) 发布真实值后读取。
    {
        TouchState st;
        st.mode = 1;
        st.yawDeg = 12.5f;
        st.pitchDeg = -3.25f;
        st.pos[0] = 1.0f; st.pos[1] = 2.0f; st.pos[2] = 3.0f;
        st.w = 3840; st.h = 2160;
        st.rayOnCard = true;
        bridge.PublishTouch(st);
        SelfTestHttp r;
        const bool reqOk = http("GET", "/touch/state", "", r);
        check("state_published",
              reqOk && r.code == 200 && Has(r.body, "\"mode\":\"ray\"") && Has(r.body, "\"yaw\":12.500") &&
                  Has(r.body, "\"pitch\":-3.250") && Has(r.body, "\"pos\":[1.000,2.000,3.000]") &&
                  Has(r.body, "\"w\":3840,\"h\":2160") && Has(r.body, "\"ray_on_card\":true"),
              r.body);
    }

    // 3) 解析 + 入队 + 出队：look。
    {
        SelfTestHttp r;
        const bool reqOk = http("POST", "/touch/look", "{\"dx\":12.5,\"dy\":-3.0}", r);
        TouchCommand c;
        const bool pop = bridge.PopTouchCommand(c);
        check("look_enqueue",
              reqOk && r.code == 200 && Has(r.body, "\"ok\":true") && Has(r.body, "\"queued\":true") && pop &&
                  c.type == TouchCommand::Type::Look && c.dx == 12.5f && c.dy == -3.0f,
              r.body);
        TouchCommand none;
        check("look_queue_empty_after_pop", !bridge.PopTouchCommand(none));
    }
    // 4) move 分量与 ms 的 clamp。
    {
        SelfTestHttp r;
        const bool reqOk = http("POST", "/touch/move", "{\"forward\":2.0,\"right\":-3.0,\"up\":0.5,\"ms\":5000}", r);
        TouchCommand c;
        const bool pop = bridge.PopTouchCommand(c);
        check("move_clamp",
              reqOk && r.code == 200 && pop && c.type == TouchCommand::Type::Move &&
                  c.forward == 1.0f && c.right == -1.0f && c.up == 0.5f && c.ms == 2000,
              r.body);
    }
    // 5) 全零向量/ms=0 = 停止命令。
    {
        SelfTestHttp r;
        const bool reqOk = http("POST", "/touch/move", "{\"forward\":0,\"right\":0,\"up\":0,\"ms\":0}", r);
        TouchCommand c;
        const bool pop = bridge.PopTouchCommand(c);
        check("move_stop", reqOk && r.code == 200 && pop && c.type == TouchCommand::Type::Move && c.ms == 0,
              r.body);
    }
    // 6) pointer。
    {
        SelfTestHttp r;
        const bool reqOk = http("POST", "/touch/pointer", "{\"x\":0.5,\"y\":0.42}", r);
        TouchCommand c;
        const bool pop = bridge.PopTouchCommand(c);
        check("pointer_enqueue",
              reqOk && r.code == 200 && pop && c.type == TouchCommand::Type::Pointer && c.x == 0.5f &&
                  std::fabs(c.y - 0.42f) < 1e-6f,
              r.body);
    }
    // 7) button（含枚举字段）。
    {
        SelfTestHttp r;
        const bool reqOk = http("POST", "/touch/button", "{\"x\":0.5,\"y\":0.42,\"button\":\"wheel\",\"action\":\"wheel\",\"notches\":-2}", r);
        TouchCommand c;
        const bool pop = bridge.PopTouchCommand(c);
        check("button_enqueue",
              reqOk && r.code == 200 && pop && c.type == TouchCommand::Type::Button &&
                  c.button == TouchButton::Wheel && c.action == TouchAction::Wheel && c.notches == -2,
              r.body);
    }
    // 8) 未知字段 / 未知 action / 缺字段 必须是合法 JSON 的 ok:false，且不入队。
    {
        SelfTestHttp r1, r2, r3, r4;
        const bool o1 = http("POST", "/touch/look", "{\"dx\":1,\"dy\":2,\"bogus\":3}", r1);
        const bool o2 = http("POST", "/touch/button", "{\"x\":0.5,\"y\":0.5,\"button\":\"left\",\"action\":\"tap\"}", r2);
        const bool o3 = http("POST", "/touch/pointer", "{\"x\":0.5}", r3);
        const bool o4 = http("POST", "/touch/nope", "{}", r4);
        TouchCommand c;
        check("bad_requests",
              o1 && r1.code == 400 && Has(r1.body, "\"ok\":false") &&
                  o2 && r2.code == 400 && Has(r2.body, "\"ok\":false") &&
                  o3 && r3.code == 400 && Has(r3.body, "\"ok\":false") &&
                  o4 && r4.code == 400 && Has(r4.body, "\"ok\":false") && !bridge.PopTouchCommand(c),
              r1.body + " | " + r2.body + " | " + r3.body + " | " + r4.body);
    }
    // 9) back。
    {
        SelfTestHttp r;
        const bool reqOk = http("POST", "/touch/back", "{}", r);
        TouchCommand c;
        const bool pop = bridge.PopTouchCommand(c);
        check("back_enqueue", reqOk && r.code == 200 && pop && c.type == TouchCommand::Type::Back, r.body);
    }
    // 10) 同帧多条命令按到达顺序出队。
    {
        SelfTestHttp r1, r2, r3;
        const bool o1 = http("POST", "/touch/look", "{\"dx\":1,\"dy\":1}", r1);
        const bool o2 = http("POST", "/touch/button", "{\"x\":0.2,\"y\":0.3,\"button\":\"left\",\"action\":\"click\"}", r2);
        const bool o3 = http("POST", "/touch/back", "{}", r3);
        TouchCommand a, b, c;
        const bool p1 = bridge.PopTouchCommand(a), p2 = bridge.PopTouchCommand(b), p3 = bridge.PopTouchCommand(c);
        check("queue_order",
              o1 && o2 && o3 && p1 && p2 && p3 && a.type == TouchCommand::Type::Look &&
                  b.type == TouchCommand::Type::Button && c.type == TouchCommand::Type::Back,
              r1.body);
    }
    // 11) /entity/* 的旧路由与队列仍然独立工作（不受 /touch/* 影响）。
    {
        std::vector<EntityCardRef> cards;
        EntityCardRef e;
        e.index = 0; e.hwnd = 0x1234; e.title = L"selftest"; e.popup = false;
        e.x = 0.1f; e.y = 0.2f; e.z = 0.3f;
        cards.push_back(e);
        bridge.Publish(42, EntityOwner::Local, EntityPhase::Moving, DirectX::XMFLOAT3{1, 2, 3},
                       DirectX::XMFLOAT3{4, 5, 6}, true, 0x1234, 0, L"selftest", cards);
        SelfTestHttp r;
        const bool stateOk = http("GET", "/entity/state", "", r) && r.code == 200 &&
                             Has(r.body, "\"seq\":42") && Has(r.body, "\"owner\":\"local\"") &&
                             Has(r.body, "\"phase\":\"moving\"") && Has(r.body, "\"wallCount\":1") &&
                             Has(r.body, "\"focused_card\":0");
        SelfTestHttp rs;
        const bool stopOk = http("POST", "/entity/stop", "{}", rs) && rs.code == 200 && Has(rs.body, "\"ok\":true");
        EntityCommand ec;
        const bool pop = bridge.PopCommand(ec);
        TouchCommand tc;
        check("entity_routes_intact",
              stateOk && stopOk && pop && ec.type == EntityCommand::Type::Stop && !bridge.PopTouchCommand(tc),
              r.body + " | " + rs.body);
    }

    bridge.Stop();
    const bool pass = failures == 0;
    Logf(L"[touch] api-selftest %ls checks=%d failures=%d", pass ? L"PASS" : L"FAIL", checks, failures);
    return pass ? 0 : 1;
}

}  // namespace ps
