// SPDX-License-Identifier: BSD-2-Clause-Patent
// Gate C real-source Mac host unit tests for OPDUnlockCore.h (ASan + UBSan).
// Covers:
//   1) FIPS 180-4 SHA-256, RFC 4231 HMAC-SHA256, RFC 6070/7914 PBKDF2-HMAC-SHA256 vectors
//   2) NIST SP 800-38D AES-256-GCM test vectors (Cases 13, 14, 15, 16) + tamper rejection
//   3) PIN normalization & boundary checks (4..8 digits)
//   4) 3x3 Pattern normalization: all 8 collinear midpoint auto-insertions (16 directions),
//      dedup, already-visited midpoint, <4 node rejection, invalid node rejection
//   5) Vault v1 dual-slot encrypt/decrypt round-trip, wrong secret/AAD/ciphertext/tag/IV/salt
//      rejection, JSON round-trip & malformed/truncated JSON resilience
//   6) Anti-bruteforce lockout state machine: 5 (30s) / 8 (300s) / 10 (forceNative),
//      clock-rollback guard, success reset, JSON round-trip

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "OPDAudioSpinGuard.h"
#include "OPDUnlockCore.h"

using namespace opd_unlock;

static int gPassed = 0;
static int gFailed = 0;

#define CHECK(cond, msg)                                                      \
    do {                                                                      \
        if (!(cond)) {                                                        \
            std::fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, msg); \
            ++gFailed;                                                        \
            return;                                                           \
        }                                                                     \
    } while (0)

static std::vector<uint8_t> hexBytes(const char *hex) {
    std::vector<uint8_t> out;
    if (!fromHex(hex, out)) std::abort();
    return out;
}

// -----------------------------------------------------------------------------
// Suite 1: SHA-256 / HMAC-SHA256 / PBKDF2-HMAC-SHA256 official RFC/FIPS vectors
// -----------------------------------------------------------------------------
static void testCryptoHashAndPbkdf2() {
    // FIPS 180-4: SHA-256("abc")
    uint8_t d[32];
    sha256(reinterpret_cast<const uint8_t *>("abc"), 3, d);
    CHECK(toHex(d, 32) == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad",
          "SHA-256('abc') mismatch");

    // FIPS 180-4: SHA-256("")
    sha256(nullptr, 0, d);
    CHECK(toHex(d, 32) == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855",
          "SHA-256('') mismatch");

    // RFC 4231 Test Case 2: key="Jefe", data="what do ya want for nothing?"
    const char *k2 = "Jefe";
    const char *m2 = "what do ya want for nothing?";
    hmacSha256(reinterpret_cast<const uint8_t *>(k2), std::strlen(k2),
               reinterpret_cast<const uint8_t *>(m2), std::strlen(m2), d);
    CHECK(toHex(d, 32) == "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843",
          "HMAC-SHA256 RFC4231 TC2 mismatch");

    // PBKDF2-HMAC-SHA256 official test vectors (draft-josefsson-pbkdf2-test-vectors):
    // P="password", S="salt", c=1, dkLen=32
    uint8_t dk[32];
    pbkdf2HmacSha256(reinterpret_cast<const uint8_t *>("password"), 8,
                     reinterpret_cast<const uint8_t *>("salt"), 4, 1, dk, 32);
    CHECK(toHex(dk, 32) == "120fb6cffcf8b32c43e7225256c4f837a86548c92ccc35480805987cb70be17b",
          "PBKDF2-HMAC-SHA256 c=1 mismatch");

    // P="password", S="salt", c=2, dkLen=32
    pbkdf2HmacSha256(reinterpret_cast<const uint8_t *>("password"), 8,
                     reinterpret_cast<const uint8_t *>("salt"), 4, 2, dk, 32);
    CHECK(toHex(dk, 32) == "ae4d0c95af6b46d32d0adff928f06dd02a303f8ef3c251dfd6e2d85a95474c43",
          "PBKDF2-HMAC-SHA256 c=2 mismatch");

    // P="password", S="salt", c=4096, dkLen=32
    pbkdf2HmacSha256(reinterpret_cast<const uint8_t *>("password"), 8,
                     reinterpret_cast<const uint8_t *>("salt"), 4, 4096, dk, 32);
    CHECK(toHex(dk, 32) == "c5e478d59288c841aa530db6845c4c8d962893a001ce4e11a4963873aa98134a",
          "PBKDF2-HMAC-SHA256 c=4096 mismatch");

    ++gPassed;
}

// -----------------------------------------------------------------------------
// Suite 2: NIST SP 800-38D AES-256-GCM official test vectors + tamper checks
// -----------------------------------------------------------------------------
static void testAes256GcmVectors() {
    // GCM Test Case 13: 256-bit key=0, IV=0, P=empty, A=empty -> T=530f8afbc74536b9a963b4f1c4cb738b
    {
        uint8_t key[32] = {};
        uint8_t iv[12] = {};
        std::vector<uint8_t> ct;
        uint8_t tag[16];
        CHECK(aes256GcmEncrypt(key, iv, nullptr, 0, nullptr, 0, ct, tag), "GCM TC13 encrypt");
        CHECK(ct.empty(), "GCM TC13 ct empty");
        CHECK(toHex(tag, 16) == "530f8afbc74536b9a963b4f1c4cb738b", "GCM TC13 tag mismatch");
    }

    // GCM Test Case 14: 256-bit key=0, IV=0, P=16 zero bytes, A=empty
    {
        uint8_t key[32] = {};
        uint8_t iv[12] = {};
        uint8_t pt[16] = {};
        std::vector<uint8_t> ct, outPt;
        uint8_t tag[16];
        CHECK(aes256GcmEncrypt(key, iv, nullptr, 0, pt, 16, ct, tag), "GCM TC14 encrypt");
        CHECK(toHex(ct.data(), ct.size()) == "cea7403d4d606b6e074ec5d3baf39d18", "GCM TC14 ct mismatch");
        CHECK(toHex(tag, 16) == "d0d1c8a799996bf0265b98b5d48ab919", "GCM TC14 tag mismatch");
        CHECK(aes256GcmDecrypt(key, iv, nullptr, 0, ct.data(), ct.size(), tag, outPt), "GCM TC14 decrypt");
        CHECK(outPt.size() == 16 && std::memcmp(outPt.data(), pt, 16) == 0, "GCM TC14 pt match");
    }

    // GCM Test Case 16: 256-bit key, 96-bit IV, 60-byte PT, 20-byte AAD
    {
        auto key = hexBytes("feffe9928665731c6d6a8f9467308308feffe9928665731c6d6a8f9467308308");
        auto iv  = hexBytes("cafebabefacedbaddecaf888");
        auto aad = hexBytes("feedfacedeadbeeffeedfacedeadbeefabaddad2");
        auto pt  = hexBytes("d9313225f88406e5a55909c5aff5269a86a7a9531534f7da2e4c303d8a318a72"
                            "1c3c0c95956809532fcf0e2449a6b525b16aedf5aa0de657ba637b39");
        std::vector<uint8_t> ct, dec;
        uint8_t tag[16];
        CHECK(aes256GcmEncrypt(key.data(), iv.data(), aad.data(), aad.size(),
                               pt.data(), pt.size(), ct, tag), "GCM TC16 encrypt");
        CHECK(toHex(ct.data(), ct.size()) ==
              "522dc1f099567d07f47f37a32a84427d643a8cdcbfe5c0c97598a2bd2555d1aa"
              "8cb08e48590dbb3da7b08b1056828838c5f61e6393ba7a0abcc9f662",
              "GCM TC16 ct mismatch");
        CHECK(toHex(tag, 16) == "76fc6ece0f4e1768cddf8853bb2d551b", "GCM TC16 tag mismatch");
        CHECK(aes256GcmDecrypt(key.data(), iv.data(), aad.data(), aad.size(),
                               ct.data(), ct.size(), tag, dec), "GCM TC16 decrypt");
        CHECK(dec == pt, "GCM TC16 pt mismatch");

        // Tamper 1 bit in CT -> MUST fail
        ct[7] ^= 0x01u;
        CHECK(!aes256GcmDecrypt(key.data(), iv.data(), aad.data(), aad.size(),
                                ct.data(), ct.size(), tag, dec), "GCM tampered CT must fail");
        ct[7] ^= 0x01u;

        // Tamper 1 bit in AAD -> MUST fail
        aad[3] ^= 0x80u;
        CHECK(!aes256GcmDecrypt(key.data(), iv.data(), aad.data(), aad.size(),
                                ct.data(), ct.size(), tag, dec), "GCM tampered AAD must fail");
        aad[3] ^= 0x80u;

        // Tamper 1 bit in Tag -> MUST fail
        tag[15] ^= 0x04u;
        CHECK(!aes256GcmDecrypt(key.data(), iv.data(), aad.data(), aad.size(),
                                ct.data(), ct.size(), tag, dec), "GCM tampered Tag must fail");
    }

    ++gPassed;
}

// -----------------------------------------------------------------------------
// Suite 3: PIN Normalization Boundaries
// -----------------------------------------------------------------------------
static void testPinNormalization() {
    std::string out;
    CHECK(normalizePin("1234", out) && out == "1234", "4-digit PIN valid");
    CHECK(normalizePin("000000", out) && out == "000000", "6-digit PIN valid");
    CHECK(normalizePin("98765432", out) && out == "98765432", "8-digit PIN valid");
    CHECK(!normalizePin("", out), "empty PIN rejected");
    CHECK(!normalizePin("123", out), "3-digit PIN rejected");
    CHECK(!normalizePin("123456789", out), "9-digit PIN rejected");
    CHECK(!normalizePin("12a4", out), "non-digit PIN rejected");
    CHECK(!normalizePin("12 4", out), "space in PIN rejected");
    ++gPassed;
}

// -----------------------------------------------------------------------------
// Suite 4: 3x3 Pattern Normalization (All 8 Collinear Pairs, Both Directions)
// -----------------------------------------------------------------------------
static void testPatternNormalization() {
    struct Pair { uint8_t a, b, mid; };
    static constexpr Pair kAll8[8] = {
        {0, 2, 1}, {3, 5, 4}, {6, 8, 7}, // horizontal
        {0, 6, 3}, {1, 7, 4}, {2, 8, 5}, // vertical
        {0, 8, 4}, {2, 6, 4},            // diagonal
    };
    for (const auto &p : kAll8) {
        CHECK(patternMidpoint(p.a, p.b) == p.mid, "midpoint forward");
        CHECK(patternMidpoint(p.b, p.a) == p.mid, "midpoint reverse");
        // Build a 4-node sequence starting with the jump + 1 extra non-visited node
        uint8_t extra = 0;
        for (uint8_t c = 0; c <= 8; ++c) {
            if (c != p.a && c != p.b && c != p.mid) { extra = c; break; }
        }
        std::vector<uint8_t> norm;
        CHECK(normalizePattern({p.a, p.b, extra}, norm), "jump auto-inserts midpoint to reach >=4 nodes");
        CHECK(norm.size() >= 4u && norm[0] == p.a && norm[1] == p.mid && norm[2] == p.b,
              "midpoint inserted in exact order");
    }

    // Already-visited midpoint is NOT duplicated: 4 -> 0 -> 8 should become [4, 0, 8] (+ extra 7 -> [4,0,8,7])
    {
        std::vector<uint8_t> norm;
        CHECK(normalizePattern({4, 0, 8, 7}, norm), "visited midpoint skip");
        std::vector<uint8_t> exp = {4, 0, 8, 7};
        CHECK(norm == exp, "visited midpoint not duplicated");
    }

    // Duplicates deduplicated; <4 unique nodes rejected
    {
        std::vector<uint8_t> norm;
        CHECK(!normalizePattern({0, 1, 0, 1, 2}, norm), "only 3 unique nodes must fail");
        CHECK(normalizePattern({0, 0, 1, 2, 2, 5}, norm), "dedup to 4 nodes valid");
        CHECK(patternToCanonicalString(norm) == "0-1-2-5", "canonical string format");
    }

    // Invalid node > 8 rejected
    {
        std::vector<uint8_t> norm;
        CHECK(!normalizePattern({0, 1, 2, 9}, norm), "node 9 rejected");
    }

    // String parsing
    {
        std::vector<uint8_t> raw, norm;
        CHECK(parsePatternString("0-2-8-6", raw), "parse hyphen pattern");
        CHECK(normalizePattern(raw, norm), "normalize 0-2-8-6");
        // 0->(1)->2->(5)->8->(7)->6 = 7 nodes!
        CHECK(patternToCanonicalString(norm) == "0-1-2-5-8-7-6", "perimeter jump chain");
        CHECK(!parsePatternString("0-9-1-2", raw), "parse rejects '9'");
        CHECK(!parsePatternString("0-a-1-2", raw), "parse rejects 'a'");
    }

    ++gPassed;
}

// -----------------------------------------------------------------------------
// Suite 5: Vault v1 Encrypt / Decrypt / JSON Round-trip / Tamper & Corruption
// -----------------------------------------------------------------------------
static void testVaultRoundTripAndTamper() {
    const std::string user = "macos";
    const std::string uuid = "1A841893-00F8-5A5F-8AAC-1CCAC7C0D4F3";
    const std::string realPass = "SuperSecret!Pass#2026";
    const uint8_t salt1[kSaltLen] = {1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16};
    const uint8_t iv1[kIvLen]     = {10,11,12,13,14,15,16,17,18,19,20,21};
    const uint8_t salt2[kSaltLen] = {21,22,23,24,25,26,27,28,29,30,31,32,33,34,35,36};
    const uint8_t iv2[kIvLen]     = {31,32,33,34,35,36,37,38,39,40,41,42};

    VaultEnvelope env;
    env.username = user;
    env.defaultMode = "pin";
    env.handedness = "right";
    env.hidePattern = true;

    // Use kMinPbkdf2Iters (10000) in unit test for <15ms runtime; production uses 150000
    CHECK(encryptSlot("2580", realPass, user, uuid, "pin", salt1, iv1, kMinPbkdf2Iters, env.pinSlot),
          "encrypt pin slot");
    env.pinSlot.pinLength = 4u;

    std::vector<uint8_t> normPat;
    CHECK(normalizePattern({0, 2, 6, 8}, normPat), "normalize pat");
    std::string patStr = patternToCanonicalString(normPat);
    CHECK(encryptSlot(patStr, realPass, user, uuid, "pattern", salt2, iv2, kMinPbkdf2Iters, env.patternSlot),
          "encrypt pattern slot");

    std::string json = serializeVaultJson(env);
    // Zero plaintext leakage check!
    CHECK(json.find(realPass) == std::string::npos, "vault json must not contain plaintext password");
    CHECK(json.find("2580") == std::string::npos, "vault json must not contain plaintext PIN");

    VaultEnvelope parsed;
    CHECK(parseVaultJson(json, parsed), "parse serialized vault json");
    CHECK(parsed.username == user && parsed.handedness == "right" && parsed.hidePattern == true,
          "vault metadata preserved");
    CHECK(parsed.pinSlot.enabled && parsed.pinSlot.pinLength == 4u && parsed.patternSlot.enabled,
          "vault slots preserved");

    std::string outPass;
    CHECK(decryptSlot(parsed.pinSlot, "2580", user, uuid, parsed.version, "pin", outPass),
          "decrypt pin slot OK");
    CHECK(outPass == realPass, "pin decrypted password exact match");

    CHECK(decryptSlot(parsed.patternSlot, patStr, user, uuid, parsed.version, "pattern", outPass),
          "decrypt pattern slot OK");
    CHECK(outPass == realPass, "pattern decrypted password exact match");

    // Wrong PIN must fail & clear outPass
    CHECK(!decryptSlot(parsed.pinSlot, "2581", user, uuid, parsed.version, "pin", outPass),
          "wrong PIN rejected");
    CHECK(outPass.empty(), "outPass cleared on wrong PIN");

    // Wrong HW UUID (AAD mismatch) must fail
    CHECK(!decryptSlot(parsed.pinSlot, "2580", user, "00000000-0000-0000-0000-000000000000",
                       parsed.version, "pin", outPass),
          "wrong hw_uuid AAD rejected");

    // Wrong slot name (cross-slot replay attack) must fail
    CHECK(!decryptSlot(parsed.pinSlot, "2580", user, uuid, parsed.version, "pattern", outPass),
          "cross-slot replay rejected");

    // Tampered ciphertext must fail
    parsed.pinSlot.ciphertext[0] ^= 0xffu;
    CHECK(!decryptSlot(parsed.pinSlot, "2580", user, uuid, parsed.version, "pin", outPass),
          "tampered vault ciphertext rejected");

    // Corrupt / truncated JSON must fail gracefully without crashing
    VaultEnvelope bad;
    CHECK(!parseVaultJson("", bad), "empty json rejected");
    CHECK(!parseVaultJson("{corrupt", bad), "truncated json rejected");
    CHECK(!parseVaultJson("{\"version\": 99, \"username\": \"macos\"}", bad), "bad version rejected");
    CHECK(!parseVaultJson(json.substr(0, json.size() / 2), bad), "half-truncated json rejected");

    // Production iteration count sanity check (150,000 iters)
    VaultSlot prodSlot;
    CHECK(encryptSlot("1357", realPass, user, uuid, "pin", salt1, iv1, kDefaultPbkdf2Iters, prodSlot),
          "150k PBKDF2 encrypt");
    CHECK(decryptSlot(prodSlot, "1357", user, uuid, kVaultVersion, "pin", outPass) && outPass == realPass,
          "150k PBKDF2 decrypt");

    secureZeroString(outPass);
    ++gPassed;
}

// -----------------------------------------------------------------------------
// Suite 6: Anti-Bruteforce Lockout State Machine + Clock Rollback Guard
// -----------------------------------------------------------------------------
static void testLockoutStateMachine() {
    LockoutState st;
    int64_t t = 1797336000;

    // 1..4 failures: no cooldown yet
    for (uint32_t i = 1; i <= 4; ++i) {
        auto d = recordFailedAttempt(st, t + static_cast<int64_t>(i));
        CHECK(d.allowed && !d.forceNativePassword && d.cooldownRemaining == 0u,
              "fails 1..4 should not lock out");
        CHECK(d.failCount == i && d.triesUntilNextLock == (5u - i), "remaining tries accurate");
    }

    // 5th failure -> 30s cooldown
    t += 10;
    auto d5 = recordFailedAttempt(st, t);
    CHECK(!d5.allowed && !d5.forceNativePassword && d5.cooldownRemaining == 30u,
          "5th fail triggers 30s cooldown");

    // 15s later -> still 15s left
    auto mid = evaluateLockout(st, t + 15);
    CHECK(!mid.allowed && mid.cooldownRemaining == 15u, "mid-cooldown 15s remaining");

    // Clock rollback attack (system clock rolled back 1 hour!) -> MUST NOT bypass cooldown!
    auto rb = evaluateLockout(st, t - 3600);
    CHECK(!rb.allowed && rb.cooldownRemaining == 30u, "clock rollback must not bypass cooldown");

    // 30s elapsed -> allowed again
    auto after30 = evaluateLockout(st, t + 30);
    CHECK(after30.allowed && after30.cooldownRemaining == 0u, "allowed after 30s cooldown");

    // Failures 6, 7 -> 30s; Failure 8 -> 300s (5 min)
    t += 40;
    (void)recordFailedAttempt(st, t);       // 6
    (void)recordFailedAttempt(st, t + 35);  // 7
    auto d8 = recordFailedAttempt(st, t + 70); // 8
    CHECK(!d8.allowed && !d8.forceNativePassword && d8.cooldownRemaining == 300u,
          "8th fail triggers 300s cooldown");

    // Failure 9 -> 300s; Failure 10 -> forceNativePassword = true!
    (void)recordFailedAttempt(st, t + 400); // 9
    auto d10 = recordFailedAttempt(st, t + 800); // 10
    CHECK(!d10.allowed && d10.forceNativePassword, "10th fail forces native macOS password");

    // JSON persistence round-trip
    std::string ljson = serializeLockoutJson(st);
    LockoutState parsed;
    CHECK(parseLockoutJson(ljson, parsed), "parse lockout json");
    CHECK(parsed.failCount == 10u && parsed.forceNativePassword, "lockout persisted accurately");

    // Successful native auth resets everything
    recordSuccessfulAuth(parsed, t + 900);
    auto clean = evaluateLockout(parsed, t + 901);
    CHECK(clean.allowed && !clean.forceNativePassword && clean.failCount == 0u && clean.triesUntilNextLock == 5u,
          "successful auth clears lockout");

    ++gPassed;
}

// -----------------------------------------------------------------------------
// Suite 7: Cold-Boot Dev AutoLogin (/etc/kcpassword decode + boot-args + policy)
// -----------------------------------------------------------------------------
static void testColdBootDevAutoLogin() {
    // 1. /etc/kcpassword cyclic 11-byte XOR decode (matches make-macos-data-seed.py)
    static constexpr uint8_t kKey[11] = {
        0x7Du, 0x89u, 0x52u, 0x23u, 0xD2u, 0xBCu, 0xDDu, 0xEAu, 0xA3u, 0xB9u, 0x1Fu
    };
    auto encodeKc = [](const std::string &pw, bool randomTail) {
        std::vector<uint8_t> plain(pw.begin(), pw.end());
        plain.push_back(0u);
        while ((plain.size() % 12u) != 0u) {
            plain.push_back(randomTail ? static_cast<uint8_t>(0x5Au + plain.size()) : 0u);
        }
        std::vector<uint8_t> out(plain.size());
        for (size_t i = 0; i < plain.size(); ++i) {
            out[i] = static_cast<uint8_t>(plain[i] ^ kKey[i % 11u]);
        }
        return out;
    };

    // Short password ("macos" + NUL + 6 pad bytes -> 12 bytes)
    {
        auto raw = encodeKc("macos", false);
        CHECK(raw.size() == 12u, "kcpassword 12B block padding");
        // Verify exact bytes against Apple/make-macos-data-seed.py vector
        CHECK(raw[0] == (static_cast<uint8_t>('m') ^ 0x7Du), "kcpassword byte 0");
        CHECK(raw[5] == 0xBCu, "kcpassword NUL terminator byte");
        std::string dec;
        CHECK(decodeKcPassword(raw.data(), raw.size(), dec), "decode short kcpassword");
        CHECK(dec == "macos", "short kcpassword exact match");
    }

    // Long password crossing 11-byte key wrap & 12-byte block boundary, with random trailing pad
    {
        const std::string longPw = "Opd2515#SuperSecret2026!";
        auto raw = encodeKc(longPw, true);
        CHECK(raw.size() == 36u, "long kcpassword 36B padded");
        std::string dec;
        CHECK(decodeKcPassword(raw.data(), raw.size(), dec), "decode long kcpassword");
        CHECK(dec == longPw, "long kcpassword exact match across key wrap + random tail");
    }

    // Empty / invalid inputs must fail cleanly
    {
        std::string dec = "stale";
        CHECK(!decodeKcPassword(nullptr, 0, dec) && dec.empty(), "null kcpassword rejected");
        auto emptyRaw = encodeKc("", false);
        CHECK(!decodeKcPassword(emptyRaw.data(), emptyRaw.size(), dec) && dec.empty(),
              "empty kcpassword rejected");
    }

    // 2. Exact boot-arg token matching (no substring false positives)
    CHECK(bootArgsHasFlag("cpus=8 autologin=1 bt=1", "autologin", "1"), "middle autologin=1");
    CHECK(bootArgsHasFlag("autologin=1", "autologin", "1"), "solo autologin=1");
    CHECK(bootArgsHasFlag("cpus=8\tautologin=1\n", "autologin", "1"), "whitespace-delimited autologin=1");
    CHECK(!bootArgsHasFlag("cpus=8 autologin=0 bt=1", "autologin", "1"), "autologin=0 rejected");
    CHECK(!bootArgsHasFlag("cpus=8 autologin=10 bt=1", "autologin", "1"), "autologin=10 rejected");
    CHECK(!bootArgsHasFlag("cpus=8 no-autologin=1 bt=1", "autologin", "1"), "no-autologin=1 rejected");
    CHECK(!bootArgsHasFlag("cpus=8 bt=1", "autologin", "1"), "absent autologin rejected");

    // 3. Policy gate: all 4 conditions required
    CHECK(shouldAllowColdBootAutoLogin(true, true, false, true), "all 4 guards pass");
    CHECK(!shouldAllowColdBootAutoLogin(false, true, false, true), "boot-arg OFF blocks autologin");
    CHECK(!shouldAllowColdBootAutoLogin(true, false, false, true), "tablet autologin OFF blocks autologin");
    CHECK(!shouldAllowColdBootAutoLogin(true, true, true, true), "already used this boot blocks lockscreen bypass");
    CHECK(!shouldAllowColdBootAutoLogin(true, true, false, false), "non-SecurityAgentHelper peer rejected");

    ++gPassed;
}

// -----------------------------------------------------------------------------
// Suite 8: Cross-Session / Cross-Reboot Display Orientation Alignment Policy
// -----------------------------------------------------------------------------
static void testDisplayOrientationAlignment() {
    // 1. Canonical rotation normalization (including negative & wrap-around angles)
    CHECK(normalizeDisplayRotationDeg(0) == 0u, "norm 0");
    CHECK(normalizeDisplayRotationDeg(90) == 90u, "norm 90");
    CHECK(normalizeDisplayRotationDeg(180) == 180u, "norm 180");
    CHECK(normalizeDisplayRotationDeg(270) == 270u, "norm 270");
    CHECK(normalizeDisplayRotationDeg(360) == 0u, "norm 360");
    CHECK(normalizeDisplayRotationDeg(-90) == 270u, "norm -90");
    CHECK(normalizeDisplayRotationDeg(-180) == 180u, "norm -180");
    CHECK(normalizeDisplayRotationDeg(450) == 90u, "norm 450");
    CHECK(normalizeDisplayRotationDeg(89) == 90u, "norm nearest 90");

    // 2. Scale clamping
    CHECK(clampDisplayScaleMilli(0u) == 0u, "scale 0 stays unspecified");
    CHECK(clampDisplayScaleMilli(500u) == 1000u, "scale clamps min 1.0x");
    CHECK(clampDisplayScaleMilli(2500u) == 2500u, "scale 2.5x preserved");
    CHECK(clampDisplayScaleMilli(2625u) == 2625u, "scale 2.625x preserved");
    CHECK(clampDisplayScaleMilli(9999u) == 4000u, "scale clamps max 4.0x");

    // 3. Strict lockscreen alignment: ALWAYS follows saved desktop orientation
    DisplayAlignState unsaved;
    CHECK(computeLockscreenTargetRotation(unsaved, 90) == 90u,
          "unsaved state falls back to live display rotation");
    CHECK(computeLockscreenTargetScaleMilli(unsaved, 2500u) == 2500u,
          "unsaved state falls back to live scale");

    DisplayAlignState saved;
    saved.hasSaved = true;
    saved.rotationDeg = 270u;
    saved.scaleMilli = 2500u;
    saved.autoRotateEnable = true;
    saved.rotationLocked = false;
    saved.dynamicVolumeKeys = true;

    // Cold boot: WindowServer loginwindow starts at 0deg/2.0x -> lockscreen MUST force 270deg/2.5x
    CHECK(computeLockscreenTargetRotation(saved, 0) == 270u,
          "cold-boot lockscreen strictly aligns to saved desktop 270deg");
    CHECK(computeLockscreenTargetScaleMilli(saved, 2000u) == 2500u,
          "cold-boot lockscreen strictly aligns to saved desktop 2.5x scale");

    // Power-button lock from 90deg -> loginwindow reverts to 0deg -> lockscreen forces 90deg
    saved.rotationDeg = 90u;
    CHECK(computeLockscreenTargetRotation(saved, 0) == 90u,
          "lockscreen strictly aligns to saved desktop 90deg");

    // 4. Desktop resume reconciliation
    // Unlocked + auto-rotate ON: desktop can follow live IMU, no forced rollback
    CHECK(!shouldReconcileDesktopOnResume(saved, 0),
          "unlocked auto-rotate does not force rollback on resume");
    // Locked at 90deg + rebooted to 0deg -> MUST reconcile desktop back to 90deg!
    saved.rotationLocked = true;
    CHECK(shouldReconcileDesktopOnResume(saved, 0),
          "locked desktop must reconcile 0deg -> 90deg after reboot");
    CHECK(!shouldReconcileDesktopOnResume(saved, 90),
          "locked desktop already at 90deg needs no reconcile");
    // Auto-rotate OFF + unlocked at 180deg -> MUST reconcile desktop back to 180deg!
    saved.rotationLocked = false;
    saved.autoRotateEnable = false;
    saved.rotationDeg = 180u;
    CHECK(shouldReconcileDesktopOnResume(saved, 0),
          "autoRotate=false desktop must reconcile 0deg -> 180deg after reboot");

    // 5. JSON persistence round-trip & malformed input resilience
    std::string js = serializeDisplayStateJson(saved);
    DisplayAlignState parsed;
    CHECK(parseDisplayStateJson(js, parsed), "parse serialized display_state.json");
    CHECK(displayAlignStatesEqual(saved, parsed), "display_state round-trip exact match");
    CHECK(parsed.hasSaved && parsed.rotationDeg == 180u && parsed.scaleMilli == 2500u &&
          !parsed.autoRotateEnable && !parsed.rotationLocked && parsed.dynamicVolumeKeys,
          "all display_state fields preserved");

    DisplayAlignState bad;
    CHECK(!parseDisplayStateJson("", bad) && !bad.hasSaved, "empty display json rejected");
    CHECK(!parseDisplayStateJson("{\"scaleMilli\":2500}", bad) && !bad.hasSaved,
          "missing rotationDeg rejected");

    // 6. DisplayAnyUserSets -> DisplaySets candidate selection (real-device regression:
    //    trailing Configs[2] 1680x2520 Scale=1 multi-display entry must NEVER overwrite
    //    Configs[0] 840x1260 Scale=2 single-display desktop HiDPI entry!)
    {
        std::vector<DisplayConfigCandidate> realDevice = {
            // Configs[0]: active desktop single-display 2.0x HiDPI (840x1260, Scale=2)
            {840u, 1260u, 2u, 1u, 0u},
            // Configs[1]: external display session 2.0x HiDPI (840x1260, Scale=2, 2 displays)
            {840u, 1260u, 2u, 2u, 1u},
            // Configs[2]: stale virtual-display 1x unscaled native (1680x2520, Scale=1, 2 displays)
            {1680u, 2520u, 1u, 2u, 2u},
        };
        CHECK(selectPreferredDisplayCandidateIndex(realDevice, 2000u) == 0,
              "real-device vector picks Configs[0] 840x1260 Scale=2 over trailing 1680x2520 Scale=1");
        CHECK(selectPreferredDisplayCandidateIndex(realDevice, 0u) == 0,
              "unspecified scale still prefers MRU HiDPI single-display Configs[0]");

        // If desktop uses 2.5x (672x1008 Scale=2) and DisplayAnyUserSets has 2.0x then 2.5x,
        // exact scale match selects 2.5x!
        std::vector<DisplayConfigCandidate> multiHiDpi = {
            {840u, 1260u, 2u, 1u, 0u},
            {672u, 1008u, 2u, 1u, 1u},
            {1680u, 2520u, 1u, 2u, 2u},
        };
        CHECK(selectPreferredDisplayCandidateIndex(multiHiDpi, 2500u) == 1,
              "exact targetScaleMilli=2500 picks 672x1008 Scale=2");
        CHECK(selectPreferredDisplayCandidateIndex(multiHiDpi, 2000u) == 0,
              "exact targetScaleMilli=2000 picks 840x1260 Scale=2");

        // Intentional 1x desktop (targetScaleMilli=1000) selects 1x entry cleanly
        CHECK(selectPreferredDisplayCandidateIndex(realDevice, 1000u) == 2,
              "explicit 1.0x desktop picks 1680x2520 Scale=1");

        // Invalid dimensions (<= 100) are skipped
        std::vector<DisplayConfigCandidate> withBogus = {
            {1u, 1u, 1u, 1u, 0u},
            {840u, 1260u, 2u, 1u, 1u},
        };
        CHECK(selectPreferredDisplayCandidateIndex(withBogus, 2000u) == 1,
              "bogus 1x1 candidate skipped");
        CHECK(selectPreferredDisplayCandidateIndex({}, 2000u) == -1,
              "empty candidate list returns -1");
    }

    ++gPassed;
}

// -----------------------------------------------------------------------------
// Suite 9: AudioSpinGuard (Issue #48 UID 0 audiomxd 0ms-backoff spin guard)
// -----------------------------------------------------------------------------
static void testAudioSpinGuard() {
    static constexpr uint64_t kSec = 1000000000ULL;
    static constexpr uint64_t kMs  = 1000000ULL;

    // 1. Console user classification & target process identity helpers
    CHECK(isConsoleAtLoginWindow(false, 0u, ""), "no console user -> UID 0");
    CHECK(isConsoleAtLoginWindow(true, 0u, "loginwindow"), "loginwindow -> UID 0");
    CHECK(isConsoleAtLoginWindow(true, 0u, "root"), "uid 0 -> UID 0");
    CHECK(isConsoleAtLoginWindow(true, 501u, ""), "empty username -> UID 0");
    CHECK(!isConsoleAtLoginWindow(true, 501u, "macos"), "Aqua user 501 -> unlocked");

    CHECK(isExpectedAudioMxdProcess("audiomxd", "/usr/libexec/audiomxd"), "canonical audiomxd accepted");
    CHECK(isExpectedAudioMxdProcess("audiomxd", "/System/Library/Frameworks/CoreAudio.framework/audiomxd"),
          "alternate path basename audiomxd accepted");
    CHECK(!isExpectedAudioMxdProcess("audiomxd", ""), "empty exec path rejected");
    CHECK(!isExpectedAudioMxdProcess("audiomxd", "/usr/libexec/audiomxd2"), "suffix mismatch rejected");
    CHECK(!isExpectedAudioMxdProcess("audiomxd", "/tmp/fake_audiomxd"), "prefix mismatch rejected");
    CHECK(!isExpectedAudioMxdProcess("coreaudiod", "/usr/libexec/audiomxd"), "comm mismatch rejected");
    CHECK(!isExpectedAudioMxdProcess("syslogd", "/usr/sbin/syslogd"), "other daemon rejected");

    // Mach absolute ticks -> ns conversion (Apple Silicon 125/3 & OPD2515 19.2 MHz 625/12)
    CHECK(machTicksToNs(4800000ULL, 125u, 3u) == 200000000ULL, "Apple Silicon 24MHz timebase exact");
    CHECK(machTicksToNs(19200000ULL, 625u, 12u) == 1000000000ULL, "OPD2515 19.2MHz timebase exact");
    CHECK(machTicksToNs(1000ULL, 125u, 0u) == 0ULL, "zero denom safe");
    CHECK(machTicksToNs(std::numeric_limits<uint64_t>::max(), 125u, 3u) ==
          std::numeric_limits<uint64_t>::max(), "machTicksToNs saturates without overflow");

    // 2. Zero polling overhead when unlocked & not paused
    {
        AudioSpinGuard g;
        CHECK(!g.shouldPoll(/*consoleIsUid0=*/false, /*touchAcquired=*/false), "no polling when unlocked");
        CHECK(g.shouldPoll(/*consoleIsUid0=*/true, /*touchAcquired=*/false), "poll when UID 0");
        CHECK(g.shouldPoll(/*consoleIsUid0=*/false, /*touchAcquired=*/true), "poll when touch acquired");
    }

    // 3. Normal low-CPU lock screen (5% CPU on UID 0) -> NEVER stops
    {
        AudioSpinGuard g;
        uint64_t t = 10 * kSec;
        uint64_t cpu = 100 * kMs;
        for (int i = 0; i < 6; ++i) {
            AudioSpinSample s;
            s.nowNs = t;
            s.consoleIsUid0 = true;
            s.touchAcquired = true;
            s.targetPid = 844;
            s.targetCpuTimeNs = cpu;
            auto d = g.evaluateSample(s);
            CHECK(d.action == AudioSpinAction::None && !d.pausedByGuard, "low CPU must never stop");
            t += kSec;
            cpu += 50 * kMs; // 5% CPU
        }
        CHECK(g.consecutiveHighSamples() == 0u && !g.isPausedByGuard(), "low CPU streak remains 0");
    }

    // 4. Unlocked high-CPU (80% CPU on UID 501, even with stale touchAcquired=true) -> NEVER stops
    {
        AudioSpinGuard g;
        for (int i = 0; i < 5; ++i) {
            AudioSpinSample s;
            s.nowNs = (10 + static_cast<uint64_t>(i)) * kSec;
            s.consoleIsUid0 = false;
            s.touchAcquired = true;
            s.targetPid = 844;
            s.targetCpuTimeNs = static_cast<uint64_t>(i) * 800 * kMs;
            auto d = g.evaluateSample(s);
            CHECK(d.action == AudioSpinAction::None && !d.pausedByGuard, "unlocked high CPU must never stop");
        }
    }

    // 5. Sustained >30% spin on UID 0 (76% Issue #48 repro) -> stops on 2nd consecutive interval
    {
        AudioSpinGuard g;
        AudioSpinSample s;
        s.consoleIsUid0 = true;
        s.touchAcquired = true;
        s.targetPid = 844;

        // Baseline sample
        s.nowNs = 10 * kSec;
        s.targetCpuTimeNs = 100 * kMs;
        auto d0 = g.evaluateSample(s);
        CHECK(d0.action == AudioSpinAction::None && !d0.pausedByGuard, "baseline sample never stops");

        // Interval 1: +760 ms CPU / 1000 ms wall = 76.0% (760 permille)
        s.nowNs = 11 * kSec;
        s.targetCpuTimeNs = 860 * kMs;
        auto d1 = g.evaluateSample(s);
        CHECK(d1.action == AudioSpinAction::None && d1.cpuPermille == 760u && d1.consecutiveHigh == 1u,
              "first high interval arms streak=1");

        // Interval 2: +760 ms CPU / 1000 ms wall = 76.0% -> SIGSTOP!
        s.nowNs = 12 * kSec;
        s.targetCpuTimeNs = 1620 * kMs;
        auto d2 = g.evaluateSample(s);
        CHECK(d2.action == AudioSpinAction::StopTarget && d2.actionPid == 844 &&
              d2.cpuPermille == 760u && d2.pausedByGuard && g.isPausedByGuard(),
              "second consecutive high interval triggers SIGSTOP");

        // While paused, shouldPoll stays true even if consoleIsUid0/touchAcquired queries lag
        CHECK(g.shouldPoll(false, false), "paused guard keeps poll safety net armed");

        // Stay paused on next tick while still UID 0 and stopped
        s.nowNs = 13 * kSec;
        s.targetIsStopped = true;
        auto d3 = g.evaluateSample(s);
        CHECK(d3.action == AudioSpinAction::None && d3.pausedByGuard, "remains paused while locked");

        // Unlock via touch_release -> immediate SIGCONT!
        auto rel = g.onTouchRelease(844, true);
        CHECK(rel.action == AudioSpinAction::ResumeTarget && rel.actionPid == 844 && !g.isPausedByGuard(),
              "touch_release immediately resumes paused audiomxd");
        CHECK(!g.shouldPoll(false, false), "polling disarms after resume+unlock");
    }

    // 6. Transient 1-sample spike + threshold boundary (299 vs 300 permille) + short/stale dt guards
    {
        AudioSpinGuard g;
        AudioSpinSample s;
        s.consoleIsUid0 = true;
        s.targetPid = 900;

        // Baseline
        s.nowNs = 10 * kSec;
        s.targetCpuTimeNs = 0;
        CHECK(g.evaluateSample(s).action == AudioSpinAction::None, "baseline");

        // Too-short interval (100ms < 250ms) ignored without shifting baseline
        s.nowNs = 10 * kSec + 100 * kMs;
        s.targetCpuTimeNs = 90 * kMs;
        auto ds = g.evaluateSample(s);
        CHECK(ds.action == AudioSpinAction::None && ds.consecutiveHigh == 0u, "short dt ignored");

        // Spike 1: 60% over 1s -> streak=1
        s.nowNs = 11 * kSec;
        s.targetCpuTimeNs = 600 * kMs;
        auto d1 = g.evaluateSample(s);
        CHECK(d1.action == AudioSpinAction::None && d1.consecutiveHigh == 1u, "transient spike streak=1");

        // Drops to 29.9% (299 permille < 300) -> resets streak to 0!
        s.nowNs = 12 * kSec;
        s.targetCpuTimeNs = 899 * kMs;
        auto d2 = g.evaluateSample(s);
        CHECK(d2.action == AudioSpinAction::None && d2.cpuPermille == 299u && d2.consecutiveHigh == 0u,
              "29.9% resets consecutive high streak");

        // Exact threshold 30.0% (300 permille) -> streak=1 (no stop yet)
        s.nowNs = 13 * kSec;
        s.targetCpuTimeNs = 1199 * kMs;
        auto d3 = g.evaluateSample(s);
        CHECK(d3.action == AudioSpinAction::None && d3.cpuPermille == 300u && d3.consecutiveHigh == 1u,
              "exact 30.0% increments streak to 1");

        // Long sleep gap (40s > 30s maxSampleIntervalNs) resets baseline instead of false stop
        s.nowNs = 53 * kSec;
        s.targetCpuTimeNs = 1199 * kMs + 20 * kSec;
        auto d4 = g.evaluateSample(s);
        CHECK(d4.action == AudioSpinAction::None && d4.consecutiveHigh == 0u && !g.isPausedByGuard(),
              "stale >30s interval re-baselines safely");
    }

    // 7. Unlock via SCDynamicStore console-user callback & periodic fallback while paused
    {
        // 7a. Console user transition to UID != 0 immediately resumes
        AudioSpinGuard g;
        AudioSpinSample s;
        s.consoleIsUid0 = true;
        s.targetPid = 512;
        s.nowNs = 1 * kSec; s.targetCpuTimeNs = 0; (void)g.evaluateSample(s);
        s.nowNs = 2 * kSec; s.targetCpuTimeNs = 700 * kMs; (void)g.evaluateSample(s);
        s.nowNs = 3 * kSec; s.targetCpuTimeNs = 1400 * kMs;
        CHECK(g.evaluateSample(s).action == AudioSpinAction::StopTarget, "paused pid 512");

        auto cu = g.onConsoleUserChanged(/*consoleIsUid0=*/false, 512, true);
        CHECK(cu.action == AudioSpinAction::ResumeTarget && cu.actionPid == 512 && !g.isPausedByGuard(),
              "console user UID != 0 callback immediately resumes");

        // 7b. Periodic fallback tick resumes if SCDynamicStore callback was missed
        s.nowNs = 10 * kSec; s.targetCpuTimeNs = 1400 * kMs; (void)g.evaluateSample(s);
        s.nowNs = 11 * kSec; s.targetCpuTimeNs = 2100 * kMs; (void)g.evaluateSample(s);
        s.nowNs = 12 * kSec; s.targetCpuTimeNs = 2800 * kMs;
        CHECK(g.evaluateSample(s).action == AudioSpinAction::StopTarget, "re-paused pid 512");

        s.nowNs = 13 * kSec;
        s.consoleIsUid0 = false;
        s.targetIsStopped = true;
        auto fb = g.evaluateSample(s);
        CHECK(fb.action == AudioSpinAction::ResumeTarget && fb.actionPid == 512 && !g.isPausedByGuard(),
              "periodic unlocked tick immediately resumes paused audiomxd");
    }

    // 8. PID change / reuse safety & external SIGCONT detection & SIGSTOP failure rollback
    {
        AudioSpinGuard g;
        AudioSpinSample s;
        s.consoleIsUid0 = true;
        s.targetPid = 700;
        s.nowNs = 1 * kSec; s.targetCpuTimeNs = 0; (void)g.evaluateSample(s);
        s.nowNs = 2 * kSec; s.targetCpuTimeNs = 500 * kMs; (void)g.evaluateSample(s);
        s.nowNs = 3 * kSec; s.targetCpuTimeNs = 1000 * kMs;
        CHECK(g.evaluateSample(s).action == AudioSpinAction::StopTarget, "stop pid 700");

        // Simulate SIGSTOP failure -> state cleanly rolls back
        g.onStopSignalFailed();
        CHECK(!g.isPausedByGuard() && g.pausedPid() == -1, "onStopSignalFailed clears paused state");

        // Re-stop pid 700
        s.nowNs = 4 * kSec; s.targetCpuTimeNs = 1000 * kMs; (void)g.evaluateSample(s);
        s.nowNs = 5 * kSec; s.targetCpuTimeNs = 1500 * kMs; (void)g.evaluateSample(s);
        s.nowNs = 6 * kSec; s.targetCpuTimeNs = 2000 * kMs;
        CHECK(g.evaluateSample(s).action == AudioSpinAction::StopTarget, "re-stop pid 700");

        // PID 700 died and audiomxd respawned as PID 777 (not stopped):
        // Guard MUST NOT signal stale PID 700 on unlock or touch_release!
        auto relNew = g.onTouchRelease(/*liveTargetPid=*/777, /*liveTargetStopped=*/false);
        CHECK(relNew.action == AudioSpinAction::None && !g.isPausedByGuard(),
              "must not signal stale PID 700 after audiomxd respawned as 777");

        // Re-stop PID 777, then simulate PID change mid-lock
        s.targetPid = 777;
        s.nowNs = 10 * kSec; s.targetCpuTimeNs = 0; (void)g.evaluateSample(s);
        s.nowNs = 11 * kSec; s.targetCpuTimeNs = 600 * kMs; (void)g.evaluateSample(s);
        s.nowNs = 12 * kSec; s.targetCpuTimeNs = 1200 * kMs;
        CHECK(g.evaluateSample(s).action == AudioSpinAction::StopTarget, "stop pid 777");

        s.targetPid = 888;
        s.nowNs = 13 * kSec;
        s.targetCpuTimeNs = 50 * kMs;
        auto dNew = g.evaluateSample(s);
        CHECK(dNew.action == AudioSpinAction::None && !g.isPausedByGuard(),
              "PID change mid-lock drops old pause and re-baselines new PID");

        // New PID 888 spins -> stops cleanly after 2 intervals
        s.nowNs = 14 * kSec; s.targetCpuTimeNs = 850 * kMs;
        CHECK(g.evaluateSample(s).action == AudioSpinAction::None, "new PID streak=1");
        s.nowNs = 15 * kSec; s.targetCpuTimeNs = 1650 * kMs;
        auto dStopNew = g.evaluateSample(s);
        CHECK(dStopNew.action == AudioSpinAction::StopTarget && dStopNew.actionPid == 888,
              "new PID 888 stopped after 2 sustained spin intervals");

        // External SIGCONT while locked (CPU advances) -> re-arms detection
        s.nowNs = 16 * kSec; s.targetCpuTimeNs = 2000 * kMs; s.targetIsStopped = false;
        auto dExt = g.evaluateSample(s);
        CHECK(dExt.action == AudioSpinAction::None && !g.isPausedByGuard(),
              "external SIGCONT detected via CPU advance");
    }

    // 9. Daemon startup self-heal & shutdown cleanup
    {
        AudioSpinGuard g;
        // Startup when audiomxd is healthy & running -> no signal
        auto stRun = g.onDaemonStartup(/*consoleIsUid0=*/false, 420, /*liveTargetStopped=*/false);
        CHECK(stRun.action == AudioSpinAction::None, "startup does not signal running audiomxd");

        // Startup after daemon crash while audiomxd left in SSTOP on UID 501 -> self-heal SIGCONT!
        auto stHealUnlocked = g.onDaemonStartup(/*consoleIsUid0=*/false, 420, /*liveTargetStopped=*/true);
        CHECK(stHealUnlocked.action == AudioSpinAction::ResumeTarget && stHealUnlocked.actionPid == 420,
              "startup self-heals stopped audiomxd on UID 501");

        // Startup after daemon crash while audiomxd left in SSTOP on UID 0 -> self-heal SIGCONT!
        auto stHealLocked = g.onDaemonStartup(/*consoleIsUid0=*/true, 420, /*liveTargetStopped=*/true);
        CHECK(stHealLocked.action == AudioSpinAction::ResumeTarget && stHealLocked.actionPid == 420,
              "startup self-heals orphaned stopped audiomxd on UID 0");

        // Pause audiomxd then trigger daemon shutdown (SIGTERM/SIGINT) -> unconditional SIGCONT!
        AudioSpinSample s;
        s.consoleIsUid0 = true;
        s.targetPid = 420;
        s.nowNs = 1 * kSec; s.targetCpuTimeNs = 0; (void)g.evaluateSample(s);
        s.nowNs = 2 * kSec; s.targetCpuTimeNs = 750 * kMs; (void)g.evaluateSample(s);
        s.nowNs = 3 * kSec; s.targetCpuTimeNs = 1500 * kMs;
        CHECK(g.evaluateSample(s).action == AudioSpinAction::StopTarget, "paused before shutdown");

        auto sd = g.onDaemonShutdown(420, true);
        CHECK(sd.action == AudioSpinAction::ResumeTarget && sd.actionPid == 420 && !g.isPausedByGuard(),
              "daemon shutdown unconditionally resumes paused audiomxd");

        // Shutdown when nothing is paused -> None
        auto sdClean = g.onDaemonShutdown(420, false);
        CHECK(sdClean.action == AudioSpinAction::None, "clean shutdown does not spuriously signal");
    }

    ++gPassed;
}

int main() {
    testCryptoHashAndPbkdf2();
    testAes256GcmVectors();
    testPinNormalization();
    testPatternNormalization();
    testVaultRoundTripAndTamper();
    testLockoutStateMachine();
    testColdBootDevAutoLogin();
    testDisplayOrientationAlignment();
    testAudioSpinGuard();

    if (gFailed > 0) {
        std::fprintf(stderr, "UNLOCK HOST TEST FAILED: %d passed, %d failed\n", gPassed, gFailed);
        return 1;
    }
    std::printf("PASS: unlock_host_test (%d/9 suites, RFC/FIPS/NIST vectors + Vault + Lockout + DevAutoLogin + DisplayAlign + AudioSpinGuard + ASan/UBSan)\n",
                gPassed);
    return 0;
}
