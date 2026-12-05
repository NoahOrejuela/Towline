// towline.cpp - local Windows RPC endpoint-mapper enumerator with compact JSON output.
//
// Scope: read-only local RPC endpoint inventory on Windows. Watch mode is opt-in,
// foreground-only, and does not install a service or configure automatic startup.
//
// Build (x64, Windows SDK):  cl /nologo /EHsc /MT /O2 /W4 towline.cpp /Fe:towline.exe rpcrt4.lib advapi32.lib
// Build (mingw-w64):         x86_64-w64-mingw32-g++ -std=c++17 -O2 -Wall -Wextra -static -o towline.exe towline.cpp -lrpcrt4 -ladvapi32
//
// Layers:
//   core  portable logic, no Windows headers; unit-tested natively on Linux with mocks
//   plat  Windows glue for local endpoint enumeration, host metadata, timestamps, and stdout
//   cli   option parsing, envelope rendering, exit codes
//
// Native tests exercise the portable core with deterministic mocks. The Windows API
// layer must still be validated on supported Windows versions.

#include <algorithm>
#include <cctype>
#include <cwchar>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <csignal>
#include <chrono>
#include <thread>
#include <string>
#include <utility>
#include <vector>

namespace tw {

constexpr int kSchema = 1;
constexpr const char* kTool = "towline";
constexpr const char* kVersion = "0.2.0";

// ---------------------------------------------------------------------------
// core: tiny JSON DOM + serializer (RFC 8259; output is always valid UTF-8)
// ---------------------------------------------------------------------------

struct Json {
    enum class T { Null, Bool, Num, Str, Arr, Obj };
    T t = T::Null;
    bool b = false;
    long long n = 0;
    std::string s;
    std::vector<Json> a;
    std::vector<std::pair<std::string, Json>> o;

    static Json null() { return Json(); }
    static Json boolean(bool v) { Json j; j.t = T::Bool; j.b = v; return j; }
    static Json num(long long v) { Json j; j.t = T::Num; j.n = v; return j; }
    static Json str(std::string v) { Json j; j.t = T::Str; j.s = std::move(v); return j; }
    static Json array() { Json j; j.t = T::Arr; return j; }
    static Json object() { Json j; j.t = T::Obj; return j; }

    void push(Json v) { a.push_back(std::move(v)); }                               // Arr only
    void set(std::string key, Json v) { o.emplace_back(std::move(key), std::move(v)); }  // Obj only
};

// Decodes one UTF-8 code point. Returns the byte count, or 0 when the sequence is
// malformed (overlong, surrogate, out of range, truncated).
static int utf8Decode(const unsigned char* p, size_t avail, unsigned& cp) {
    if (avail == 0) return 0;
    const unsigned char c = p[0];
    if (c < 0x80) { cp = c; return 1; }
    int len;
    unsigned v;
    if ((c & 0xE0) == 0xC0) { len = 2; v = c & 0x1Fu; }
    else if ((c & 0xF0) == 0xE0) { len = 3; v = c & 0x0Fu; }
    else if ((c & 0xF8) == 0xF0) { len = 4; v = c & 0x07u; }
    else return 0;
    if (avail < static_cast<size_t>(len)) return 0;
    for (int i = 1; i < len; ++i) {
        if ((p[i] & 0xC0) != 0x80) return 0;
        v = (v << 6) | (p[i] & 0x3Fu);
    }
    const unsigned mincp = len == 2 ? 0x80u : len == 3 ? 0x800u : 0x10000u;
    if (v < mincp || v > 0x10FFFFu || (v >= 0xD800u && v <= 0xDFFFu)) return 0;
    cp = v;
    return len;
}

// Appends s as a JSON string literal. Malformed UTF-8 bytes become U+FFFD escapes so
// the document stays parseable even when a third-party string is not clean.
static void appendJsonString(std::string& out, const std::string& s) {
    out.push_back('"');
    for (size_t i = 0; i < s.size();) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        if (c == '"') { out += "\\\""; ++i; continue; }
        if (c == '\\') { out += "\\\\"; ++i; continue; }
        if (c < 0x20) {
            char buf[8];
            switch (c) {
                case '\n': out += "\\n"; break;
                case '\t': out += "\\t"; break;
                case '\r': out += "\\r"; break;
                case '\b': out += "\\b"; break;
                case '\f': out += "\\f"; break;
                default:
                    std::snprintf(buf, sizeof buf, "\\u%04x", c);
                    out += buf;
            }
            ++i;
            continue;
        }
        if (c < 0x80) { out.push_back(static_cast<char>(c)); ++i; continue; }
        unsigned cp = 0;
        const int n = utf8Decode(reinterpret_cast<const unsigned char*>(s.data()) + i, s.size() - i, cp);
        if (n > 0) {
            out.append(s, i, static_cast<size_t>(n));
            i += static_cast<size_t>(n);
        } else {
            out += "\\ufffd";  // replacement character
            ++i;
        }
    }
    out.push_back('"');
}

static void serializeJson(const Json& j, bool pretty, int depth, std::string& out) {
    auto nl = [pretty](std::string& o, int d) {
        if (pretty) {
            o.push_back('\n');
            o.append(static_cast<size_t>(d) * 2, ' ');
        }
    };
    switch (j.t) {
        case Json::T::Null: out += "null"; break;
        case Json::T::Bool: out += j.b ? "true" : "false"; break;
        case Json::T::Num: {
            char buf[32];
            std::snprintf(buf, sizeof buf, "%lld", j.n);
            out += buf;
            break;
        }
        case Json::T::Str: appendJsonString(out, j.s); break;
        case Json::T::Arr:
            if (j.a.empty()) { out += "[]"; break; }
            out.push_back('[');
            for (size_t i = 0; i < j.a.size(); ++i) {
                if (i) out.push_back(',');
                nl(out, depth + 1);
                serializeJson(j.a[i], pretty, depth + 1, out);
            }
            nl(out, depth);
            out.push_back(']');
            break;
        case Json::T::Obj:
            if (j.o.empty()) { out += "{}"; break; }
            out.push_back('{');
            for (size_t i = 0; i < j.o.size(); ++i) {
                if (i) out.push_back(',');
                nl(out, depth + 1);
                appendJsonString(out, j.o[i].first);
                out.push_back(':');
                if (pretty) out.push_back(' ');
                serializeJson(j.o[i].second, pretty, depth + 1, out);
            }
            nl(out, depth);
            out.push_back('}');
            break;
    }
}

static std::string toJson(const Json& j, bool pretty) {
    std::string out;
    serializeJson(j, pretty, 0, out);
    return out;
}

// ---------------------------------------------------------------------------
// core: small string helpers (ASCII only; used for identifiers and tokens)
// ---------------------------------------------------------------------------

static std::string asciiLower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

// Accepts the 36-character form with or without hyphens or braces; returns the
// canonical lowercase hyphenated form, or "" when the input is not a UUID.
static std::string normalizeUuid(const std::string& in) {
    std::string hex;
    for (char c : in) {
        if (c == '{' || c == '}' || c == '-') continue;
        if (std::isxdigit(static_cast<unsigned char>(c))) {
            hex.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
            continue;
        }
        return {};
    }
    if (hex.size() != 32) return {};
    return hex.substr(0, 8) + "-" + hex.substr(8, 4) + "-" + hex.substr(12, 4) + "-" +
           hex.substr(16, 4) + "-" + hex.substr(20, 12);
}

// Formats the Windows UUID layout (Data1, Data2, Data3, Data4[8]) as the canonical
// lowercase string. Used by the Windows layer and by the mocks in the test build.
static std::string formatUuidParts(unsigned long d1, unsigned d2, unsigned d3, const unsigned char* d4) {
    char buf[40];
    std::snprintf(buf, sizeof buf, "%08lx-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x",
                  d1, d2 & 0xFFFFu, d3 & 0xFFFFu, d4[0], d4[1], d4[2], d4[3], d4[4], d4[5], d4[6], d4[7]);
    return buf;
}

// ===========================================================================
// core: model
// ===========================================================================

// One endpoint-mapper element: an interface, an object UUID, a binding and an annotation.
struct EpmEntry {
    std::string uuid;      // interface UUID, canonical lowercase
    unsigned verMajor = 0;
    unsigned verMinor = 0;
    std::string objUuid;   // empty when the element has no object UUID (nil)
    std::string ann;       // annotation, may be empty
    std::string proto;     // protocol sequence: ncalrpc, ncacn_np, ncacn_ip_tcp, ...
    std::string endpoint;  // may be empty
    std::string addr;      // network address, may be empty
    std::string options;   // binding options, may be empty
    std::string bind;      // string binding as returned by RpcBindingToStringBindingW
};

struct Options {
    bool pretty = false;
    bool flat = false;
    bool bare = false;
    bool quiet = false;
    bool showHelp = false;
    bool showVersion = false;
    bool watch = false;
    unsigned intervalMs = 5000;
    unsigned cycles = 0;  // 0 means run until SIGINT/SIGTERM
    std::string outputFile;
    std::vector<std::string> protos;  // lowercase protocol sequences to keep
    std::string uuid;                 // normalized interface UUID to keep ("" = any)
    bool haveVersion = false;
    unsigned verMajor = 0;
    unsigned verMinor = 0;
};

// ---- interface name hints -------------------------------------------------
// UUID -> interface name. Every entry was checked against the Microsoft Open
// Specifications page or the Open Group C706 page listed in README.md. A UUID alone
// identifies the interface, so no version is stored. Extend by adding rows here.
struct KnownIf {
    const char* uuid;
    const char* name;
};
static const KnownIf kKnownInterfaces[] = {
    {"e1af8308-5d1f-11c9-91a4-08002b14a0fa", "epmapper"},
    {"99fcfec4-5260-101b-bbcb-00aa0021347a", "IObjectExporter"},
    {"000001a0-0000-0000-c000-000000000046", "IRemoteSCMActivator"},
    {"12345778-1234-abcd-ef00-0123456789ab", "lsarpc"},
    {"12345778-1234-abcd-ef00-0123456789ac", "samr"},
    {"12345678-1234-abcd-ef00-01234567cffb", "netlogon"},
    {"4b324fc8-1670-01d3-1278-5a47bf6ee188", "srvsvc"},
    {"6bffd098-a112-3610-9833-46c3f87e345a", "wkssvc"},
    {"12345678-1234-abcd-ef00-0123456789ab", "spoolss"},
    {"338cd001-2244-31f1-aaaa-900038001003", "winreg"},
    {"367abb81-9844-35f1-ad32-98f038001003", "svcctl"},
    {"e3514235-4b06-11d1-ab04-00c04fc2dcd2", "drsuapi"},
    {"82273fdc-e32a-18c3-3f78-827929dc23ea", "eventlog"},
    {"894de0c0-0d55-11d3-a322-00c04fa321a1", "InitShutdown"},
    {"1ff70682-0a51-30e8-076d-740be8cee98b", "ATSvc"},
    {"378e52b0-c0a9-11cf-822d-00aa0051e40f", "SASec"},
    {"86d35949-83c9-4044-b424-db363231fd0c", "ITaskSchedulerService"},
};

static const char* knownInterfaceName(const std::string& uuid) {
    for (const KnownIf& k : kKnownInterfaces)
        if (uuid == k.uuid) return k.name;
    return nullptr;
}

// ---------------------------------------------------------------------------
// core: ordering, de-duplication and grouping
// ---------------------------------------------------------------------------

static bool bindLess(const EpmEntry& a, const EpmEntry& b) {
    if (a.proto != b.proto) return a.proto < b.proto;
    if (a.endpoint != b.endpoint) return a.endpoint < b.endpoint;
    if (a.addr != b.addr) return a.addr < b.addr;
    if (a.objUuid != b.objUuid) return a.objUuid < b.objUuid;
    if (a.bind != b.bind) return a.bind < b.bind;
    return a.options < b.options;
}

static bool entryLess(const EpmEntry& a, const EpmEntry& b) {
    if (a.uuid != b.uuid) return a.uuid < b.uuid;
    if (a.verMajor != b.verMajor) return a.verMajor < b.verMajor;
    if (a.verMinor != b.verMinor) return a.verMinor < b.verMinor;
    if (bindLess(a, b)) return true;
    if (bindLess(b, a)) return false;
    return a.ann < b.ann;
}

static bool sameFlatEntry(const EpmEntry& a, const EpmEntry& b) {
    return a.uuid == b.uuid && a.verMajor == b.verMajor && a.verMinor == b.verMinor &&
           a.ann == b.ann && a.objUuid == b.objUuid && a.proto == b.proto &&
           a.endpoint == b.endpoint && a.addr == b.addr && a.options == b.options &&
           a.bind == b.bind;
}

// Sorts and removes repeated registrations of the same element.
static std::vector<EpmEntry> uniqueEntries(std::vector<EpmEntry> v) {
    std::sort(v.begin(), v.end(), entryLess);
    v.erase(std::unique(v.begin(), v.end(), sameFlatEntry), v.end());
    return v;
}

struct Bind {
    std::string proto;
    std::string endpoint;
    std::string addr;
    std::string options;
    std::string objUuid;
    std::string bind;
    bool operator==(const Bind& o) const {
        return proto == o.proto && endpoint == o.endpoint && addr == o.addr && options == o.options &&
               objUuid == o.objUuid && bind == o.bind;
    }
};

struct Interface {
    std::string uuid;
    unsigned verMajor = 0;
    unsigned verMinor = 0;
    const char* name = nullptr;  // entry of kKnownInterfaces, or nullptr
    std::vector<std::string> ann;
    std::vector<Bind> binds;
};

// Collapses entries into one record per interface UUID + version. Interfaces are
// ordered by UUID then version; bindings inside an interface by bindLess; the
// annotations are the distinct annotation strings of the interface, sorted.
static std::vector<Interface> groupInterfaces(const std::vector<EpmEntry>& entries) {
    std::vector<const EpmEntry*> refs;
    refs.reserve(entries.size());
    for (const EpmEntry& e : entries) refs.push_back(&e);
    std::sort(refs.begin(), refs.end(), [](const EpmEntry* a, const EpmEntry* b) {
        if (a->uuid != b->uuid) return a->uuid < b->uuid;
        if (a->verMajor != b->verMajor) return a->verMajor < b->verMajor;
        if (a->verMinor != b->verMinor) return a->verMinor < b->verMinor;
        return bindLess(*a, *b);
    });

    std::vector<Interface> out;
    for (const EpmEntry* e : refs) {
        const bool newInterface =
            out.empty() || out.back().uuid != e->uuid || out.back().verMajor != e->verMajor ||
            out.back().verMinor != e->verMinor;
        if (newInterface) {
            Interface in;
            in.uuid = e->uuid;
            in.verMajor = e->verMajor;
            in.verMinor = e->verMinor;
            in.name = knownInterfaceName(e->uuid);
            out.push_back(std::move(in));
        }
        Interface& cur = out.back();
        if (!e->ann.empty() && std::find(cur.ann.begin(), cur.ann.end(), e->ann) == cur.ann.end())
            cur.ann.push_back(e->ann);
        const Bind b{e->proto, e->endpoint, e->addr, e->options, e->objUuid, e->bind};
        if (std::find(cur.binds.begin(), cur.binds.end(), b) == cur.binds.end())
            cur.binds.push_back(b);
    }
    for (Interface& in : out) std::sort(in.ann.begin(), in.ann.end());
    return out;
}

// ---------------------------------------------------------------------------
// core: filters
// ---------------------------------------------------------------------------

static bool entryMatches(const EpmEntry& e, const Options& o) {
    if (!o.uuid.empty()) {
        if (e.uuid != o.uuid) return false;
        if (o.haveVersion && (e.verMajor != o.verMajor || e.verMinor != o.verMinor)) return false;
    }
    if (!o.protos.empty() &&
        std::find(o.protos.begin(), o.protos.end(), asciiLower(e.proto)) == o.protos.end())
        return false;
    return true;
}

// ---------------------------------------------------------------------------
// core: host description and the platform API the Windows layer implements
// ---------------------------------------------------------------------------

struct HostInfo {
    std::string name;     // computer name
    std::string product;  // registry ProductName (e.g. "Windows 11 Pro")
    std::string release;  // DisplayVersion (e.g. "23H2") or ReleaseId
    std::string build;    // major.minor.build.UBR
    std::string arch;     // x64, x86, arm64
    bool elevated = false;
};

// Implemented in the Windows layer (TOWLINE_MOCK: supplied by the test build).
bool towlineEnumerateEpm(std::vector<EpmEntry>& out, std::string& err);
HostInfo towlineHostInfo();
std::string towlineUtcTimestamp();
void towlineSetBinaryStdout();  // Windows: stop the CRT from turning LF into CRLF on stdout

}  // namespace tw

// ===========================================================================
// PLATFORM LAYER (Windows), part 2. Compiled only for a real Windows build.
// ===========================================================================
#if defined(_WIN32) && !defined(TOWLINE_MOCK)

#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00  // Windows 10: RegGetValueW, TOKEN_ELEVATION
#endif
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <rpc.h>
#include <fcntl.h>
#include <io.h>
#if defined(_MSC_VER)
#pragma comment(lib, "rpcrt4.lib")
#pragma comment(lib, "advapi32.lib")
#endif

namespace tw {

// ---- conversions ----------------------------------------------------------

static std::string wideToUtf8(const wchar_t* ws, int len = -1) {
    if (!ws || !*ws) return {};
    const int wlen = (len < 0) ? static_cast<int>(std::wcslen(ws)) : len;
    if (wlen <= 0) return {};
    const int need = WideCharToMultiByte(CP_UTF8, 0, ws, wlen, nullptr, 0, nullptr, nullptr);
    if (need <= 0) return {};
    std::string out(static_cast<size_t>(need), '\0');
    WideCharToMultiByte(CP_UTF8, 0, ws, wlen, &out[0], need, nullptr, nullptr);
    return out;
}

static std::string rpcStrToUtf8(RPC_WSTR s) {
    return s ? wideToUtf8(reinterpret_cast<const wchar_t*>(s)) : std::string();
}

// RPC status values for error text, as numbers so the build does not depend on
// which RPC_S_* macros a particular SDK defines:
//   5    RPC_S_ACCESS_DENIED (= ERROR_ACCESS_DENIED)
//   1702  RPC_S_INVALID_BINDING
//   1722  RPC_S_SERVER_UNAVAILABLE
//   1772  RPC_X_NO_MORE_ENTRIES
static std::string rpcStatusText(RPC_STATUS st) {
    const char* name = nullptr;
    switch (st) {
        case 5: name = "RPC_S_ACCESS_DENIED"; break;
        case 1702: name = "RPC_S_INVALID_BINDING"; break;
        case 1722: name = "RPC_S_SERVER_UNAVAILABLE"; break;
        case 1772: name = "RPC_X_NO_MORE_ENTRIES"; break;
        default: break;
    }
    char buf[64];
    std::snprintf(buf, sizeof buf, "%ld", static_cast<long>(st));
    return name ? std::string(name) + " (" + buf + ")" : std::string(buf);
}

// ---- registry helpers (read-only) -----------------------------------------

static std::wstring regGetString(HKEY root, const wchar_t* sub, const wchar_t* value) {
    const DWORD flags = RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ;
    DWORD cb = 0;
    if (RegGetValueW(root, sub, value, flags, nullptr, nullptr, &cb) != ERROR_SUCCESS || cb < sizeof(wchar_t))
        return {};
    std::wstring out(cb / sizeof(wchar_t), L'\0');
    if (RegGetValueW(root, sub, value, flags, nullptr, &out[0], &cb) != ERROR_SUCCESS) return {};
    out.resize(cb / sizeof(wchar_t));
    while (!out.empty() && out.back() == L'\0') out.pop_back();
    return out;
}

static bool regGetDword(HKEY root, const wchar_t* sub, const wchar_t* value, unsigned long& out) {
    DWORD data = 0;
    DWORD cb = sizeof data;
    if (RegGetValueW(root, sub, value, RRF_RT_REG_DWORD, nullptr, &data, &cb) != ERROR_SUCCESS ||
        cb != sizeof data)
        return false;
    out = data;
    return true;
}

// ---- host description -----------------------------------------------------

HostInfo towlineHostInfo() {
    HostInfo h;
    wchar_t buf[256];
    DWORD n = 256;
    if (GetComputerNameExW(ComputerNameDnsHostname, buf, &n)) h.name = wideToUtf8(buf, static_cast<int>(n));

    static const wchar_t* const kCv = L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion";
    h.product = wideToUtf8(regGetString(HKEY_LOCAL_MACHINE, kCv, L"ProductName").c_str());
    std::wstring release = regGetString(HKEY_LOCAL_MACHINE, kCv, L"DisplayVersion");
    if (release.empty()) release = regGetString(HKEY_LOCAL_MACHINE, kCv, L"ReleaseId");
    h.release = wideToUtf8(release.c_str());

    unsigned long major = 0, minor = 0, ubr = 0;
    regGetDword(HKEY_LOCAL_MACHINE, kCv, L"CurrentMajorVersionNumber", major);
    regGetDword(HKEY_LOCAL_MACHINE, kCv, L"CurrentMinorVersionNumber", minor);
    regGetDword(HKEY_LOCAL_MACHINE, kCv, L"UBR", ubr);
    const std::string build = wideToUtf8(regGetString(HKEY_LOCAL_MACHINE, kCv, L"CurrentBuildNumber").c_str());
    char b[96];
    std::snprintf(b, sizeof b, "%lu.%lu.%s.%lu", major, minor, build.c_str(), ubr);
    h.build = b;

    SYSTEM_INFO si;
    std::memset(&si, 0, sizeof si);
    GetNativeSystemInfo(&si);
    switch (si.wProcessorArchitecture) {
        case PROCESSOR_ARCHITECTURE_AMD64: h.arch = "x64"; break;
        case PROCESSOR_ARCHITECTURE_INTEL: h.arch = "x86"; break;
        case 12: h.arch = "arm64"; break;  // PROCESSOR_ARCHITECTURE_ARM64, missing from SDKs before Windows 10
        default: h.arch = "unknown"; break;
    }

    HANDLE token = nullptr;
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
        TOKEN_ELEVATION elev;
        std::memset(&elev, 0, sizeof elev);
        DWORD cb = 0;
        if (GetTokenInformation(token, TokenElevation, &elev, sizeof elev, &cb)) h.elevated = elev.TokenIsElevated != FALSE;
        CloseHandle(token);
    }
    return h;
}

std::string towlineUtcTimestamp() {
    SYSTEMTIME t;
    GetSystemTime(&t);
    char buf[32];
    std::snprintf(buf, sizeof buf, "%04u-%02u-%02uT%02u:%02u:%02uZ", t.wYear, t.wMonth, t.wDay, t.wHour,
                  t.wMinute, t.wSecond);
    return buf;
}

void towlineSetBinaryStdout() {
    _setmode(_fileno(stdout), _O_BINARY);
}

// ---- endpoint-mapper enumeration ------------------------------------------
//
// Uses only documented RPC runtime APIs against the local endpoint mapper:
//   RpcMgmtEpEltInqBegin(NULL, RPC_C_EP_ALL_ELTS, ...)  query every element
//   RpcMgmtEpEltInqNextW                              one element per call
//   RpcBindingToStringBindingW / RpcStringBindingParseW  split it into parts
//   RpcBindingFree / RpcStringFreeW / RpcMgmtEpEltInqDone
// The call sequence requests no elevation and writes nothing. Whether a standard
// user token is sufficient on a real Windows install was not tested here (README).

static bool isNilUuid(const UUID& u) {
    return u.Data1 == 0 && u.Data2 == 0 && u.Data3 == 0 &&
           u.Data4[0] == 0 && u.Data4[1] == 0 && u.Data4[2] == 0 && u.Data4[3] == 0 && u.Data4[4] == 0 &&
           u.Data4[5] == 0 && u.Data4[6] == 0 && u.Data4[7] == 0;
}

// Fills the protocol sequence / address / endpoint / options fields from the string
// binding using the runtime's own parser rather than a hand-written one.
static void parseStringBinding(RPC_WSTR stringBinding, EpmEntry& e) {
    RPC_WSTR wObj = nullptr;
    RPC_WSTR wProto = nullptr;
    RPC_WSTR wAddr = nullptr;
    RPC_WSTR wEndpoint = nullptr;
    RPC_WSTR wOptions = nullptr;
    const RPC_STATUS st = RpcStringBindingParseW(stringBinding, &wObj, &wProto, &wAddr, &wEndpoint, &wOptions);
    if (st == RPC_S_OK) {
        e.proto = rpcStrToUtf8(wProto);
        e.addr = rpcStrToUtf8(wAddr);
        e.endpoint = rpcStrToUtf8(wEndpoint);
        e.options = rpcStrToUtf8(wOptions);
    }
    if (wObj) RpcStringFreeW(&wObj);
    if (wProto) RpcStringFreeW(&wProto);
    if (wAddr) RpcStringFreeW(&wAddr);
    if (wEndpoint) RpcStringFreeW(&wEndpoint);
    if (wOptions) RpcStringFreeW(&wOptions);
}

bool towlineEnumerateEpm(std::vector<EpmEntry>& out, std::string& err) {
    err.clear();
    RPC_EP_INQ_HANDLE inq{};
    RPC_STATUS st = RpcMgmtEpEltInqBegin(nullptr, RPC_C_EP_ALL_ELTS, nullptr, RPC_C_VERS_ALL, nullptr, &inq);
    if (st != RPC_S_OK) {
        err = "RpcMgmtEpEltInqBegin failed: " + rpcStatusText(st);
        return false;
    }
    for (;;) {
        RPC_IF_ID ifId;
        std::memset(&ifId, 0, sizeof ifId);
        RPC_BINDING_HANDLE binding = nullptr;
        UUID obj;
        std::memset(&obj, 0, sizeof obj);
        RPC_WSTR annotation = nullptr;  // allocated by the runtime, released below
        st = RpcMgmtEpEltInqNextW(inq, &ifId, &binding, &obj, &annotation);
        if (st == RPC_X_NO_MORE_ENTRIES) break;
        if (st != RPC_S_OK) {
            err = "RpcMgmtEpEltInqNextW failed: " + rpcStatusText(st);
            break;
        }

        EpmEntry e;
        e.uuid = formatUuidParts(ifId.Uuid.Data1, ifId.Uuid.Data2, ifId.Uuid.Data3, ifId.Uuid.Data4);
        e.verMajor = ifId.VersMajor;
        e.verMinor = ifId.VersMinor;
        if (!isNilUuid(obj)) e.objUuid = formatUuidParts(obj.Data1, obj.Data2, obj.Data3, obj.Data4);
        if (annotation) {
            e.ann = rpcStrToUtf8(annotation);
            RpcStringFreeW(&annotation);
        }
        RPC_WSTR stringBinding = nullptr;
        if (binding && RpcBindingToStringBindingW(binding, &stringBinding) == RPC_S_OK && stringBinding) {
            e.bind = rpcStrToUtf8(stringBinding);
            parseStringBinding(stringBinding, e);
            RpcStringFreeW(&stringBinding);
        }
        // Only release what the runtime actually handed out: these calls are not
        // documented to accept a NULL handle, and RPC errors may surface as
        // structured exceptions rather than as return values.
        if (binding) RpcBindingFree(&binding);
        out.push_back(std::move(e));
    }
    RpcMgmtEpEltInqDone(&inq);
    return err.empty();
}

}  // namespace tw

#endif  // _WIN32 && !TOWLINE_MOCK

// ===========================================================================
// CLI: option parsing, document assembly, exit codes. Portable; towlineRun() is
// exercised end-to-end by the test build with mock platform functions.
// ===========================================================================

namespace tw {

static const char* const kUsage =
    "usage: towline [options]\n"
    "\n"
    "Enumerates local RPC endpoint registrations using the documented Windows RPC runtime API.\n"
    "Watch mode periodically reconciles endpoint inventory and emits JSON Lines change events.\n"
    "Collection is read-only; no service installation, persistence, RPC interception, or\n"
    "remote command execution is performed.\n"
    "\n"
    "options:\n"
    "  -o, --output <file>   write output to <file> (watch mode appends JSONL)\n"
    "  -p, --pretty          pretty-print one-shot JSON (watch mode remains JSONL)\n"
    "      --flat            one record per endpoint-mapper element\n"
    "      --bare            print only the records array (one-shot mode)\n"
    "      --proto <list>    keep protocol sequences in <list>, e.g. ncalrpc,ncacn_np\n"
    "      --uuid <id>       keep one interface: <uuid>[@<major>[.<minor>]]\n"
    "      --watch           enable continuous endpoint reconciliation\n"
    "      --interval <ms>   polling interval, 100..3600000 (default: 5000)\n"
    "      --cycles <n>      stop after n successful cycles; 0 means unlimited\n"
    "  -q, --quiet           suppress human-readable status on stderr\n"
    "  -h, --help            show this text\n"
    "  -V, --version         show the version\n"
    "\n"
    "exit codes: 0 success or requested stop | 1 collection/output failure | 64 bad command line\n";

static std::string versionString(unsigned major, unsigned minor) {
    char buf[16];
    std::snprintf(buf, sizeof buf, "%u.%u", major, minor);
    return buf;
}

static std::vector<std::string> splitList(const std::string& s) {
    std::vector<std::string> out;
    size_t start = 0;
    for (;;) {
        const size_t comma = s.find(',', start);
        std::string item = asciiLower(s.substr(start, comma == std::string::npos ? std::string::npos : comma - start));
    while (!item.empty() && (item.front() == ' ' || item.front() == '\t' || item.front() == '\r')) item.erase(item.begin());
    while (!item.empty() && (item.back() == ' ' || item.back() == '\t' || item.back() == '\r')) item.pop_back();
        if (!item.empty()) out.push_back(item);
        if (comma == std::string::npos) break;
        start = comma + 1;
    }
    return out;
}

// Returns 0, or 64 with `err` set. --help / --version are recorded in `o`.
static int parseArgs(int argc, char** argv, Options& o, std::string& err) {
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        const bool hasValue = i + 1 < argc;
        if (a == "-h" || a == "--help") o.showHelp = true;
        else if (a == "-V" || a == "--version") o.showVersion = true;
        else if (a == "-p" || a == "--pretty") o.pretty = true;
        else if (a == "--flat") o.flat = true;
        else if (a == "--bare") o.bare = true;
        else if (a == "-q" || a == "--quiet") o.quiet = true;
        else if (a == "--watch") o.watch = true;
        else if (a == "-o" || a == "--output" || a == "--proto" || a == "--uuid" ||
                 a == "--interval" || a == "--cycles") {
            if (!hasValue) {
                err = "option " + a + " needs a value";
                return 64;
            }
            const std::string value = argv[++i];
            if (a == "--interval" || a == "--cycles") {
                if (value.empty() || !std::all_of(value.begin(), value.end(), [](unsigned char c) { return std::isdigit(c) != 0; })) {
                    err = "option " + a + " requires a positive integer";
                    return 64;
                }
                char* end = nullptr;
                const unsigned long parsed = std::strtoul(value.c_str(), &end, 10);
                if (!end || *end != '\0' || parsed > 3600000ul || (a == "--interval" && parsed < 100ul)) {
                    err = "option " + a + " is outside its allowed range";
                    return 64;
                }
                if (a == "--interval") o.intervalMs = static_cast<unsigned>(parsed);
                else o.cycles = static_cast<unsigned>(parsed);
            } else if (a == "-o" || a == "--output") o.outputFile = value;
            else if (a == "--proto") {
                o.protos = splitList(value);
                if (o.protos.empty()) {
                    err = "option --proto needs at least one protocol sequence";
                    return 64;
                }
            } else {
                const size_t at = value.find('@');
                o.uuid = normalizeUuid(at == std::string::npos ? value : value.substr(0, at));
                if (o.uuid.empty()) {
                    err = "option --uuid: '" + value + "' is not a UUID";
                    return 64;
                }
                if (at != std::string::npos) {
                    const std::string ver = value.substr(at + 1);
                    const size_t dot = ver.find('.');
                    const std::string majorStr = ver.substr(0, dot);
                    const std::string minorStr = dot == std::string::npos ? "0" : ver.substr(dot + 1);
                    unsigned major = 0, minor = 0;
                    bool ok = !majorStr.empty() && !minorStr.empty();
                    for (char c : majorStr) { if (!std::isdigit(static_cast<unsigned char>(c))) ok = false; }
                    for (char c : minorStr) { if (!std::isdigit(static_cast<unsigned char>(c))) ok = false; }
                    if (ok) {
                        major = static_cast<unsigned>(std::strtoul(majorStr.c_str(), nullptr, 10));
                        minor = static_cast<unsigned>(std::strtoul(minorStr.c_str(), nullptr, 10));
                    }
                    if (!ok || major > 65535 || minor > 65535) {
                        err = "option --uuid: bad version in '" + value + "' (expected <major>.<minor>)";
                        return 64;
                    }
                    o.haveVersion = true;
                    o.verMajor = major;
                    o.verMinor = minor;
                }
            }
        } else {
            err = a.size() > 1 && a[0] == '-' ? "unknown option '" + a + "'" : "unexpected argument '" + a + "'";
            return 64;
        }
    }
    return 0;
}

// ---- document assembly ----------------------------------------------------

static Json bindJson(const Bind& b) {
    Json j = Json::object();
    j.set("proto", Json::str(b.proto));
    j.set("ep", Json::str(b.endpoint));
    if (!b.addr.empty()) j.set("addr", Json::str(b.addr));
    if (!b.options.empty()) j.set("options", Json::str(b.options));
    if (!b.objUuid.empty()) j.set("obj", Json::str(b.objUuid));
    j.set("bind", Json::str(b.bind));
    return j;
}

static Json entryJson(const EpmEntry& e) {
    Json j = Json::object();
    j.set("uuid", Json::str(e.uuid));
    j.set("ver", Json::str(versionString(e.verMajor, e.verMinor)));
    if (!e.ann.empty()) j.set("ann", Json::str(e.ann));
    if (!e.objUuid.empty()) j.set("obj", Json::str(e.objUuid));
    j.set("proto", Json::str(e.proto));
    j.set("ep", Json::str(e.endpoint));
    if (!e.addr.empty()) j.set("addr", Json::str(e.addr));
    if (!e.options.empty()) j.set("options", Json::str(e.options));
    j.set("bind", Json::str(e.bind));
    return j;
}

static Json interfaceJson(const Interface& in) {
    Json j = Json::object();
    j.set("uuid", Json::str(in.uuid));
    j.set("ver", Json::str(versionString(in.verMajor, in.verMinor)));
    if (in.name) j.set("name", Json::str(in.name));
    if (!in.ann.empty()) {
        Json ann = Json::array();
        for (const std::string& s : in.ann) ann.push(Json::str(s));
        j.set("ann", std::move(ann));
    }
    Json binds = Json::array();
    for (const Bind& b : in.binds) binds.push(bindJson(b));
    j.set("binds", std::move(binds));
    return j;
}

static Json envelopeStart() {
    Json j = Json::object();
    j.set("schema", Json::num(kSchema));
    j.set("tool", Json::str(kTool));
    j.set("version", Json::str(kVersion));
    j.set("generated", Json::str(towlineUtcTimestamp()));
    return j;
}

static Json errorDocument(const std::string& code, const std::string& message) {
    Json j = envelopeStart();
    Json e = Json::object();
    e.set("code", Json::str(code));
    e.set("message", Json::str(message));
    j.set("error", std::move(e));
    return j;
}

static Json hostJson(const HostInfo& h) {
    Json j = Json::object();
    j.set("name", Json::str(h.name));
    j.set("product", Json::str(h.product));
    j.set("release", Json::str(h.release));
    j.set("build", Json::str(h.build));
    j.set("arch", Json::str(h.arch));
    j.set("elevated", Json::boolean(h.elevated));
    return j;
}

// ---------------------------------------------------------------------------
// monitoring core: snapshot identity, reconciliation, and JSONL event model
// ---------------------------------------------------------------------------

struct SnapshotDelta {
    std::vector<EpmEntry> added;
    std::vector<EpmEntry> removed;
    std::vector<std::pair<EpmEntry, EpmEntry>> modified;
};

// Identity excludes mutable descriptive fields (annotation, binding options and
// rendered binding). A change to those fields is reported as endpoint_modified.
static bool sameEndpointIdentity(const EpmEntry& a, const EpmEntry& b) {
    return a.uuid == b.uuid && a.verMajor == b.verMajor && a.verMinor == b.verMinor &&
           a.objUuid == b.objUuid && a.proto == b.proto && a.endpoint == b.endpoint && a.addr == b.addr;
}

static SnapshotDelta compareSnapshots(const std::vector<EpmEntry>& previousInput,
                                      const std::vector<EpmEntry>& currentInput) {
    const std::vector<EpmEntry> previous = uniqueEntries(previousInput);
    const std::vector<EpmEntry> current = uniqueEntries(currentInput);
    SnapshotDelta delta;
    std::vector<bool> matched(current.size(), false);
    for (const EpmEntry& oldEntry : previous) {
        size_t match = current.size();
        for (size_t i = 0; i < current.size(); ++i) {
            if (!matched[i] && sameEndpointIdentity(oldEntry, current[i])) { match = i; break; }
        }
        if (match == current.size()) {
            delta.removed.push_back(oldEntry);
        } else {
            matched[match] = true;
            if (!sameFlatEntry(oldEntry, current[match]))
                delta.modified.emplace_back(oldEntry, current[match]);
        }
    }
    for (size_t i = 0; i < current.size(); ++i)
        if (!matched[i]) delta.added.push_back(current[i]);
    return delta;
}

static unsigned long long gEventSequence = 0;
static const unsigned long long gSessionToken = static_cast<unsigned long long>(
    std::chrono::steady_clock::now().time_since_epoch().count());

static Json eventEnvelope(const std::string& type) {
    Json j = Json::object();
    ++gEventSequence;
    j.set("event_id", Json::str(std::to_string(gSessionToken) + "-" + std::to_string(gEventSequence)));
    j.set("schema", Json::num(kSchema));
    j.set("tool", Json::str(kTool));
    j.set("version", Json::str(kVersion));
    j.set("timestamp", Json::str(towlineUtcTimestamp()));
    j.set("source", Json::str("local_rpc_endpoint_mapper"));
    j.set("event_type", Json::str(type));
    return j;
}

static Json endpointEvent(const std::string& type, const EpmEntry& entry) {
    Json j = eventEnvelope(type);
    j.set("endpoint", entryJson(entry));
    return j;
}

static Json modifiedEvent(const EpmEntry& before, const EpmEntry& after) {
    Json j = eventEnvelope("endpoint_modified");
    j.set("before", entryJson(before));
    j.set("after", entryJson(after));
    return j;
}

static Json statusEvent(const std::string& type, const std::string& status,
                        const std::string& message, size_t count) {
    Json j = eventEnvelope(type);
    j.set("status", Json::str(status));
    if (!message.empty()) j.set("message", Json::str(message));
    j.set("endpoint_count", Json::num(static_cast<long long>(count)));
    return j;
}

static volatile std::sig_atomic_t gStopRequested = 0;
static void requestStop(int) { gStopRequested = 1; }

static bool emitJsonLine(const Options& o, const std::string& line, FILE* out, std::string& err) {
    if (o.outputFile.empty()) {
        if (std::fwrite(line.data(), 1, line.size(), out) != line.size() || std::fflush(out) != 0) {
            err = "writing JSONL to stdout failed";
            return false;
        }
        return true;
    }
    FILE* f = std::fopen(o.outputFile.c_str(), "ab");
    if (!f) { err = "cannot open JSONL output file '" + o.outputFile + "' for append"; return false; }
    const bool ok = std::fwrite(line.data(), 1, line.size(), f) == line.size() && std::fflush(f) == 0;
    const bool closed = std::fclose(f) == 0;
    if (!ok || !closed) { err = "writing JSONL output file '" + o.outputFile + "' failed"; return false; }
    return true;
}

static bool emitEvent(const Options& o, const Json& event, FILE* out, std::string& err) {
    return emitJsonLine(o, toJson(event, false) + "\n", out, err);
}

static bool emitDelta(const Options& o, const SnapshotDelta& delta, FILE* out, std::string& err) {
    for (const EpmEntry& e : delta.added)
        if (!emitEvent(o, endpointEvent("endpoint_added", e), out, err)) return false;
    for (const EpmEntry& e : delta.removed)
        if (!emitEvent(o, endpointEvent("endpoint_removed", e), out, err)) return false;
    for (const auto& change : delta.modified)
        if (!emitEvent(o, modifiedEvent(change.first, change.second), out, err)) return false;
    return true;
}

static void waitForInterval(unsigned intervalMs) {
    unsigned remaining = intervalMs;
    while (remaining > 0u && gStopRequested == 0) {
        const unsigned slice = std::min(remaining, 100u);
        std::this_thread::sleep_for(std::chrono::milliseconds(slice));
        remaining -= slice;
    }
}

static int towlineWatch(const Options& o, FILE* out, FILE* errOut) {
    gStopRequested = 0;
    const auto oldInt = std::signal(SIGINT, requestStop);
#ifdef SIGTERM
    const auto oldTerm = std::signal(SIGTERM, requestStop);
#endif
    std::vector<EpmEntry> previous;
    bool haveBaseline = false;
    unsigned cyclesDone = 0;
    std::string err;
    Json started = statusEvent("monitor_started", "ok", "continuous endpoint inventory monitoring enabled", 0);
    if (!emitEvent(o, started, out, err)) {
        std::signal(SIGINT, oldInt);
#ifdef SIGTERM
        std::signal(SIGTERM, oldTerm);
#endif
        std::fprintf(errOut, "towline: %s\n", err.c_str());
        return 1;
    }
    if (!o.quiet) std::fprintf(errOut, "towline: watch mode started; interval=%u ms\n", o.intervalMs);

    while (gStopRequested == 0 && (o.cycles == 0 || cyclesDone < o.cycles)) {
        std::vector<EpmEntry> observed;
        std::string collectionError;
        if (!towlineEnumerateEpm(observed, collectionError)) {
            const Json failed = statusEvent("collection_error", "failed", collectionError,
                                             haveBaseline ? previous.size() : 0);
            if (!emitEvent(o, failed, out, err)) break;
            if (!o.quiet) std::fprintf(errOut, "towline: collection failed; retaining last successful baseline\n");
        } else {
            observed = uniqueEntries(std::move(observed));
            std::vector<EpmEntry> filtered;
            for (const EpmEntry& entry : observed)
                if (entryMatches(entry, o)) filtered.push_back(entry);
            observed = uniqueEntries(std::move(filtered));
            if (!haveBaseline) {
                previous = observed;
                haveBaseline = true;
                for (const EpmEntry& entry : previous) {
                    if (!emitEvent(o, endpointEvent("endpoint_observed", entry), out, err)) break;
                }
                if (!err.empty()) break;
                const Json baseline = statusEvent("baseline_completed", "ok",
                                                  "initial endpoint snapshot established", previous.size());
                if (!emitEvent(o, baseline, out, err)) break;
            } else {
                const SnapshotDelta delta = compareSnapshots(previous, observed);
                if (!emitDelta(o, delta, out, err)) break;
                const Json reconciled = statusEvent("snapshot_reconciled", "ok", "endpoint snapshot reconciled", observed.size());
                if (!emitEvent(o, reconciled, out, err)) break;
                previous = std::move(observed);
            }
            ++cyclesDone;
        }
        if (o.cycles != 0 && cyclesDone >= o.cycles) break;
        waitForInterval(o.intervalMs);
    }

    const Json stopped = statusEvent("monitor_stopped", "ok", "monitor loop stopped", haveBaseline ? previous.size() : 0);
    if (err.empty()) (void)emitEvent(o, stopped, out, err);
    std::signal(SIGINT, oldInt);
#ifdef SIGTERM
    std::signal(SIGTERM, oldTerm);
#endif
    if (!err.empty()) {
        std::fprintf(errOut, "towline: %s\n", err.c_str());
        return 1;
    }
    if (!o.quiet) std::fprintf(errOut, "towline: watch mode stopped after %u successful cycle(s)\n", cyclesDone);
    return 0;
}

// Writes `text` to stdout (binary, LF) or to the -o file. Returns false with err set.
static bool emit(const Options& o, const std::string& text, FILE* out, std::string& err) {
    if (o.outputFile.empty()) {
        if (std::fwrite(text.data(), 1, text.size(), out) != text.size() || std::fflush(out) != 0) {
            err = "writing to stdout failed";
            return false;
        }
        return true;
    }
    FILE* f = std::fopen(o.outputFile.c_str(), "wb");
    if (!f) {
        err = "cannot open output file '" + o.outputFile + "'";
        return false;
    }
    const bool ok = std::fwrite(text.data(), 1, text.size(), f) == text.size();
    const bool closed = std::fclose(f) == 0;
    if (!ok || !closed) {
        err = "writing to output file '" + o.outputFile + "' failed";
        return false;
    }
    return true;
}

// Exit codes: 0 success or requested stop, 1 collection/output failure, 64 bad command line.
static int towlineRun(int argc, char** argv, FILE* out, FILE* errOut) {
    Options o;
    std::string err;
    const int argRc = parseArgs(argc, argv, o, err);
    if (o.showHelp) { std::fputs(kUsage, out); return 0; }
    if (argRc != 0 || o.showVersion) {
        if (argRc == 0) std::fprintf(out, "%s %s\n", kTool, kVersion);
        else std::fprintf(errOut, "towline: %s\nrun 'towline --help' for usage\n", err.c_str());
        return argRc;
    }
    if (o.watch && o.bare) {
        std::fprintf(errOut, "towline: --bare is only valid in one-shot mode\n");
        return 64;
    }
    if (o.watch) return towlineWatch(o, out, errOut);

    std::vector<EpmEntry> entries;
    if (!towlineEnumerateEpm(entries, err)) {
        const std::string message = "enumerating the local endpoint mapper failed: " + err;
        std::string writeErr;
        if (!emit(o, toJson(errorDocument("ENUM_FAILED", message), o.pretty) + "\n", out, writeErr))
            std::fprintf(errOut, "towline: %s\n", writeErr.c_str());
        if (!o.quiet) std::fprintf(errOut, "towline: %s\n", message.c_str());
        return 1;
    }
    const size_t elements = entries.size();
    std::vector<EpmEntry> kept;
    for (const EpmEntry& e : entries) if (entryMatches(e, o)) kept.push_back(e);
    const std::vector<EpmEntry> flat = uniqueEntries(kept);
    const std::vector<Interface> grouped = groupInterfaces(kept);
    Json byProto = Json::object();
    std::vector<std::pair<std::string, long long>> counts;
    for (const EpmEntry& e : flat) {
        const std::string key = e.proto.empty() ? std::string("(none)") : e.proto;
        const auto it = std::find_if(counts.begin(), counts.end(), [&key](const auto& c) { return c.first == key; });
        if (it == counts.end()) counts.emplace_back(key, 1); else ++it->second;
    }
    std::sort(counts.begin(), counts.end());
    for (const auto& c : counts) byProto.set(c.first, Json::num(c.second));
    Json records = Json::array();
    if (o.flat) for (const EpmEntry& e : flat) records.push(entryJson(e));
    else for (const Interface& in : grouped) records.push(interfaceJson(in));
    Json doc;
    if (o.bare) doc = std::move(records);
    else {
        doc = envelopeStart();
        doc.set("host", hostJson(towlineHostInfo()));
        Json stats = Json::object();
        stats.set("elements", Json::num(static_cast<long long>(elements)));
        stats.set("entries", Json::num(static_cast<long long>(flat.size())));
        stats.set("interfaces", Json::num(static_cast<long long>(grouped.size())));
        stats.set("by_proto", std::move(byProto));
        doc.set(o.flat ? "entries" : "interfaces", std::move(records));
        doc.set("stats", std::move(stats));
    }
    if (!emit(o, toJson(doc, o.pretty) + "\n", out, err)) {
        std::fprintf(errOut, "towline: %s\n", err.c_str());
        return 1;
    }
    if (!o.quiet) std::fprintf(errOut, "towline: %zu element(s) -> %zu entr%s, %zu interface(s), mode=%s%s\n",
                               elements, flat.size(), flat.size() == 1 ? "y" : "ies", grouped.size(),
                               o.flat ? "flat" : "grouped", o.bare ? "+bare" : "");
    return 0;
}

}  // namespace tw

#ifndef TOWLINE_NO_MAIN
int main(int argc, char** argv) {
    tw::towlineSetBinaryStdout();
    return tw::towlineRun(argc, argv, stdout, stderr);
}
#endif
