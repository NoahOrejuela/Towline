// Native tests for Towline 0.2.0. The Windows platform layer is replaced by
// deterministic mocks; no Windows RPC calls or external network activity occur.
#ifndef TOWLINE_MOCK
#define TOWLINE_MOCK
#endif
#ifndef TOWLINE_NO_MAIN
#define TOWLINE_NO_MAIN
#endif
#include "towline.cpp"

#include <iostream>
#include <filesystem>

namespace {

std::vector<std::vector<tw::EpmEntry>> gSnapshots;
std::vector<bool> gSnapshotOk;
size_t gSnapshotIndex = 0;

bool check(bool condition, const char* message) {
    if (!condition) std::cerr << "FAIL: " << message << '\n';
    return condition;
}

tw::EpmEntry sample(const std::string& uuid, const std::string& endpoint,
                    const std::string& annotation = "test") {
    tw::EpmEntry e;
    e.uuid = uuid;
    e.verMajor = 1;
    e.verMinor = 0;
    e.ann = annotation;
    e.proto = "ncalrpc";
    e.endpoint = endpoint;
    e.bind = "ncalrpc:" + endpoint;
    return e;
}

bool writeFile(const std::string& path, const std::string& contents) {
    FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) return false;
    const bool ok = std::fwrite(contents.data(), 1, contents.size(), f) == contents.size();
    const bool closed = std::fclose(f) == 0;
    return ok && closed;
}

bool testCore() {
    bool ok = true;
    ok &= check(tw::normalizeUuid("{12345678-1234-ABCD-EF00-0123456789AB}") ==
                    "12345678-1234-abcd-ef00-0123456789ab", "UUID normalization");
    std::string escaped = tw::toJson(tw::Json::str("quote\" slash\\ newline\n"), false);
    ok &= check(escaped == "\"quote\\\" slash\\\\ newline\\n\"", "JSON escaping");
    const unsigned char tail[8] = {0, 1, 2, 3, 4, 5, 6, 7};
    ok &= check(tw::formatUuidParts(0x12345678ul, 0x1234u, 0xABCDu, tail).size() == 36u, "UUID component formatting");

    const tw::EpmEntry oldEntry = sample("11111111-1111-1111-1111-111111111111", "old", "before");
    tw::EpmEntry modified = oldEntry;
    modified.ann = "after";
    const tw::EpmEntry added = sample("22222222-2222-2222-2222-222222222222", "new");
    const tw::SnapshotDelta delta = tw::compareSnapshots({oldEntry}, {modified, added});
    ok &= check(delta.added.size() == 1, "snapshot detects addition");
    ok &= check(delta.removed.empty(), "snapshot does not invent removal");
    ok &= check(delta.modified.size() == 1, "snapshot detects metadata modification");

    tw::Options parsed;
    std::string error;
    char a0[] = "towline";
    char a1[] = "--watch";
    char a2[] = "--interval";
    char a3[] = "250";
    char a4[] = "--cycles";
    char a5[] = "3";
    char* args[] = {a0, a1, a2, a3, a4, a5};
    ok &= check(tw::parseArgs(6, args, parsed, error) == 0, "parse monitor arguments");
    ok &= check(parsed.watch && parsed.intervalMs == 250u && parsed.cycles == 3u, "monitor option values");

    tw::Options invalid;
    char b0[] = "towline";
    char b1[] = "--interval";
    char b2[] = "20";
    char* badArgs[] = {b0, b1, b2};
    error.clear();
    ok &= check(tw::parseArgs(3, badArgs, invalid, error) == 64, "reject too-short polling interval");
    return ok;
}

bool testWatchLoop() {
    bool ok = true;
    gSnapshots.clear();
    gSnapshotOk.clear();
    gSnapshotIndex = 0;
    gSnapshots.push_back({sample("11111111-1111-1111-1111-111111111111", "ep-a")});
    gSnapshots.push_back({sample("11111111-1111-1111-1111-111111111111", "ep-a"),
                          sample("22222222-2222-2222-2222-222222222222", "ep-b")});
    gSnapshotOk = {true, true};

    char a0[] = "towline";
    char a1[] = "--watch";
    char a2[] = "--interval";
    char a3[] = "100";
    char a4[] = "--cycles";
    char a5[] = "2";
    char a6[] = "--quiet";
    char* args[] = {a0, a1, a2, a3, a4, a5, a6};
    FILE* output = std::tmpfile();
    FILE* errors = std::tmpfile();
    if (!output || !errors) return check(false, "create temporary output streams");
    const int rc = tw::towlineRun(7, args, output, errors);
    std::rewind(output);
    char buffer[8192];
    const size_t n = std::fread(buffer, 1, sizeof(buffer) - 1, output);
    buffer[n] = '\0';
    const std::string text(buffer);
    ok &= check(rc == 0, "watch loop returns success");
    ok &= check(text.find("baseline_completed") != std::string::npos, "watch emits baseline event");
    ok &= check(text.find("endpoint_added") != std::string::npos, "watch emits endpoint addition");
    ok &= check(text.find("monitor_stopped") != std::string::npos, "watch emits stop event");
    std::fclose(output);
    std::fclose(errors);

    gSnapshots.clear();
    gSnapshotOk.clear();
    gSnapshotIndex = 0;
    gSnapshots.push_back({sample("33333333-3333-3333-3333-333333333333", "ep-c")});
    gSnapshots.push_back({});
    gSnapshots.push_back({});
    gSnapshotOk = {true, false, true};
    char c0[] = "towline";
    char c1[] = "--watch";
    char c2[] = "--interval";
    char c3[] = "100";
    char c4[] = "--cycles";
    char c5[] = "2";
    char c6[] = "--quiet";
    char* recoveryArgs[] = {c0, c1, c2, c3, c4, c5, c6};
    output = std::tmpfile();
    errors = std::tmpfile();
    if (!output || !errors) return check(false, "create recovery test streams");
    const int recoveryRc = tw::towlineRun(7, recoveryArgs, output, errors);
    std::rewind(output);
    char recoveryBuffer[8192];
    const size_t recoveryN = std::fread(recoveryBuffer, 1, sizeof(recoveryBuffer) - 1, output);
    recoveryBuffer[recoveryN] = '\0';
    const std::string recoveryText(recoveryBuffer);
    ok &= check(recoveryRc == 0, "watch recovers after failed collection");
    ok &= check(recoveryText.find("collection_error") != std::string::npos, "watch reports collection failure");
    ok &= check(recoveryText.find("endpoint_removed") != std::string::npos, "watch diffs against last successful baseline");
    std::fclose(output);
    std::fclose(errors);
    return ok;
}

bool testOneShotCompatibility() {
    gSnapshots.clear();
    gSnapshotOk.clear();
    gSnapshotIndex = 0;
    gSnapshots.push_back({sample("11111111-1111-1111-1111-111111111111", "ep-one"),
                          sample("22222222-2222-2222-2222-222222222222", "ep-two")});
    gSnapshotOk = {true};
    char a0[] = "towline";
    char a1[] = "--flat";
    char a2[] = "--uuid";
    char a3[] = "11111111-1111-1111-1111-111111111111";
    char a4[] = "--quiet";
    char* args[] = {a0, a1, a2, a3, a4};
    FILE* output = std::tmpfile();
    FILE* errors = std::tmpfile();
    if (!output || !errors) return check(false, "create one-shot test streams");
    const int rc = tw::towlineRun(5, args, output, errors);
    std::rewind(output);
    char buffer[8192];
    const size_t n = std::fread(buffer, 1, sizeof(buffer) - 1, output);
    buffer[n] = '\0';
    const std::string text(buffer);
    const bool ok = check(rc == 0, "one-shot mode remains functional") &&
                    check(text.find("\"version\":\"0.2.0\"") != std::string::npos, "one-shot version updated") &&
                    check(text.find("11111111-1111-1111-1111-111111111111") != std::string::npos, "one-shot UUID filter retains match") &&
                    check(text.find("22222222-2222-2222-2222-222222222222") == std::string::npos, "one-shot UUID filter excludes non-match");
    std::fclose(output);
    std::fclose(errors);
    return ok;
}

bool dumpSamples(const std::string& root) {
    const std::string dir = root + "/samples";
    std::error_code directoryError;
    std::filesystem::create_directories(dir, directoryError);
    if (directoryError) return false;
    tw::Json compact = tw::Json::object();
    compact.set("schema", tw::Json::num(tw::kSchema));
    compact.set("tool", tw::Json::str(tw::kTool));
    compact.set("version", tw::Json::str(tw::kVersion));
    compact.set("sample", tw::Json::str("compact"));
    tw::Json pretty = tw::Json::object();
    pretty.set("event_type", tw::Json::str("endpoint_added"));
    pretty.set("endpoint", tw::entryJson(sample("11111111-1111-1111-1111-111111111111", "sample-endpoint")));
    return writeFile(dir + "/compact.json", tw::toJson(compact, false) + "\n") &&
           writeFile(dir + "/pretty.json", tw::toJson(pretty, true) + "\n");
}

}  // namespace

namespace tw {

bool towlineEnumerateEpm(std::vector<EpmEntry>& out, std::string& err) {
    err.clear();
    if (gSnapshotIndex >= gSnapshots.size()) {
        out.clear();
        return true;
    }
    const size_t index = gSnapshotIndex++;
    const bool success = index >= gSnapshotOk.size() || gSnapshotOk[index];
    if (!success) { err = "mock collection failure"; return false; }
    out = gSnapshots[index];
    return true;
}

HostInfo towlineHostInfo() { HostInfo h; h.name = "test-host"; h.arch = "x64"; return h; }
std::string towlineUtcTimestamp() { return "2026-12-05T00:00:00Z"; }
void towlineSetBinaryStdout() {}

}  // namespace tw

int main(int argc, char** argv) {
    if (argc >= 2 && std::string(argv[1]) == "--dump") {
        if (argc < 3 || !dumpSamples(argv[2])) return 1;
        std::cout << "wrote sample documents\n";
        return 0;
    }
    bool ok = true;
    ok &= testCore();
    ok &= testOneShotCompatibility();
    ok &= testWatchLoop();
    std::cout << (ok ? "all tests passed" : "one or more tests failed") << '\n';
    return ok ? 0 : 1;
}
