#include "EasyTierToken.h"

#include <stdint.h>
#include <string.h>

#if defined(_WIN32)
#include <windows.h>
#include <bcrypt.h>
#pragma comment(lib, "bcrypt.lib")
static bool et_sha256(const uint8_t *data, size_t len, uint8_t out[32]) {
    BCRYPT_ALG_HANDLE hAlg = NULL;
    BCRYPT_HASH_HANDLE hHash = NULL;
    bool ok = false;
    if (BCryptOpenAlgorithmProvider(&hAlg, BCRYPT_SHA256_ALGORITHM, NULL, 0) != 0) {
        return false;
    }
    if (BCryptCreateHash(hAlg, &hHash, NULL, 0, NULL, 0, 0) == 0 &&
        BCryptHashData(hHash, (PUCHAR)data, (ULONG)len, 0) == 0 &&
        BCryptFinishHash(hHash, out, 32, 0) == 0) {
        ok = true;
    }
    if (hHash) BCryptDestroyHash(hHash);
    if (hAlg) BCryptCloseAlgorithmProvider(hAlg, 0);
    return ok;
}
#else
#include <openssl/evp.h>
static bool et_sha256(const uint8_t *data, size_t len, uint8_t out[32]) {
    unsigned int out_len = 0;
    return EVP_Digest(data, len, out, &out_len, EVP_sha256(), NULL) == 1 && out_len == 32;
}
#endif

static const char kCrockford[] = "0123456789ABCDEFGHJKMNPQRSTVWXYZ";

bool et_derive_share_token(const char *network_name, const char *network_secret, char *out) {
    if (!network_name || !network_secret || !out || !network_name[0] || !network_secret[0]) {
        return false;
    }
    /* Namespace + name + '/' + secret; longest sane easytier identities fit a
     * 512-byte buffer — reject longer inputs instead of truncating (the macOS
     * side hashes arbitrary length, but both ends agree on short identities). */
    char buf[512];
    const char *prefix = "tailremote/easytier/";
    size_t plen = strlen(prefix), nlen = strlen(network_name), slen = strlen(network_secret);
    if (plen + nlen + 1 + slen >= sizeof(buf)) {
        return false;
    }
    memcpy(buf, prefix, plen);
    memcpy(buf + plen, network_name, nlen);
    buf[plen + nlen] = '/';
    memcpy(buf + plen + nlen + 1, network_secret, slen + 1);

    uint8_t digest[32];
    if (!et_sha256((const uint8_t *)buf, strlen(buf), digest)) {
        return false;
    }
    uint32_t value = ((uint32_t)digest[0] << 24) | ((uint32_t)digest[1] << 16) |
                     ((uint32_t)digest[2] << 8) | (uint32_t)digest[3];
    /* First 30 bits as 6 Crockford characters, most significant 5 bits first —
     * byte-identical to ETAccess.deriveShareToken on macOS. */
    for (int i = 0; i < 6; ++i) {
        out[i] = kCrockford[(value >> (25 - 5 * i)) & 31u];
    }
    out[6] = '\0';
    return true;
}

static bool et_toml_value(const char *config, const char *key, char *out, size_t cap) {
    size_t klen = strlen(key);
    for (const char *p = config; (p = strstr(p, key)) != NULL; p += klen) {
        /* key must not be the tail of a longer identifier */
        if (p > config) {
            char prev = p[-1];
            if ((prev >= 'a' && prev <= 'z') || (prev >= 'A' && prev <= 'Z') ||
                prev == '_' || prev == '-' || (prev >= '0' && prev <= '9')) {
                continue;
            }
        }
        const char *after = p + klen;
        /* key must not be the prefix of a longer identifier (e.g. network_names) */
        {
            char next = *after;
            if ((next >= 'a' && next <= 'z') || (next >= 'A' && next <= 'Z') ||
                (next >= '0' && next <= '9') || next == '_' || next == '-') {
                continue;
            }
        }
        while (*after == ' ') after++;
        if (*after != '=') continue;
        after++;
        while (*after == ' ') after++;
        if (*after != '"') continue;
        after++;
        const char *end = strchr(after, '"');
        if (!end) continue;
        size_t vlen = (size_t)(end - after);
        if (vlen == 0 || vlen >= cap) continue;
        memcpy(out, after, vlen);
        out[vlen] = '\0';
        return true;
    }
    return false;
}

bool et_parse_network_identity(const char *config,
                               char *name, size_t name_cap,
                               char *secret, size_t secret_cap) {
    if (!config || !name || !secret) {
        return false;
    }
    name[0] = '\0';
    secret[0] = '\0';
    if (!et_toml_value(config, "network_name", name, name_cap)) return false;
    if (!et_toml_value(config, "network_secret", secret, secret_cap)) return false;
    return name[0] && secret[0];
}
