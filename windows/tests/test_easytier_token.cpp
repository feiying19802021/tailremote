// EasyTier share-token derivation contract (must match macOS ETAccess /
// Python reference). Same vectors as the Linux/iOS suites.
#include "EasyTierToken.h"

#include <cstdio>
#include <cstring>
#include <string>

static int failures = 0;

static void expectToken(const char* name, const char* secret, const char* want) {
    char got[8] = {0};
    bool ok = et_derive_share_token(name, secret, got);
    if (!ok || std::strcmp(got, want) != 0) {
        std::printf("FAIL token(%.20s,%.20s): ok=%d got=%s want=%s\n", name, secret, (int)ok, got, want);
        ++failures;
    }
}

static void expectReject(const char* name, const char* secret) {
    char got[8] = {0};
    if (et_derive_share_token(name, secret, got) || got[0]) {
        std::printf("FAIL reject(%.20s,%.20s) accepted: %s\n", name, secret, got);
        ++failures;
    }
}

int main() {
    expectToken("pr-test-net", "pr-test-secret", "GB84GZ");
    expectToken("test-net", "hunter2", "NNGC0V");
    expectToken("a", "b", "NKJ1V1");
    std::string bigN(100, 'n'), bigS(100, 's');
    expectToken(bigN.c_str(), bigS.c_str(), "S6Q51X");

    expectReject("", "secret");
    expectReject("name", "");
    expectReject(nullptr, "x");
    expectReject("x", nullptr);

    const char* config =
        "hostname = \"node\"\ninstance_name = \"n\"\ndhcp = true\n\n"
        "[network_identity]\nnetwork_name = \"pr-test-net\"\nnetwork_secret = \"pr-test-secret\"\n\n"
        "[[peer]]\nuri = \"tcp://relay.example:11010\"\n";
    char name[128] = {0}, secret[128] = {0};
    if (!et_parse_network_identity(config, name, sizeof(name), secret, sizeof(secret)) ||
        std::strcmp(name, "pr-test-net") != 0 || std::strcmp(secret, "pr-test-secret") != 0) {
        std::printf("FAIL parse identity: name=%s secret=%s\n", name, secret);
        ++failures;
    }
    const char* decoy = "xnetwork_name = \"bad\"\nnetwork_names = \"bad2\"\nnetwork_name = \"good\"\nnetwork_secret = \"ok\"\n";
    if (!et_parse_network_identity(decoy, name, sizeof(name), secret, sizeof(secret)) ||
        std::strcmp(name, "good") != 0) {
        std::printf("FAIL decoy parse\n");
        ++failures;
    }

    if (failures) {
        std::printf("test_easytier_token: %d FAILURES\n", failures);
        return 1;
    }
    std::printf("test_easytier_token: PASS\n");
    return 0;
}
