// 本机回环 HTTP 控制端：只做轻量解析，不引入第三方库。
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include "entity_bridge.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iomanip>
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

}  // namespace ps