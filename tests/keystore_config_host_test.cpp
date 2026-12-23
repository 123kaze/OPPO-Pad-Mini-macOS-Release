// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <algorithm>
#include <array>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <string_view>
#include <thread>

#ifndef XNU_TARGET_OS_OSX
#define XNU_TARGET_OS_OSX 1
#endif
#include "../board/opd2515/package/Opd2515KeyStoreConfig.h"
#include "../board/opd2515/package/Opd2515KeyStoreState.h"

// 26C5035r Lock Screen: aks_get_configuration(device_keybag_handle), 32 KiB OOL.
constexpr uint64_t device = static_cast<uint64_t>(-3);
constexpr uint32_t capacity = 32768;
constexpr opd2515_aks::ConfigErrors errors{
    int32_t(0xe00002c2), int32_t(0xe00002c7), int32_t(0xe00002db), int32_t(0xe00002c8)};
constexpr uint8_t guard = 0xa5;

struct Descriptor {
    std::array<uint8_t, capacity + 2> bytes;
    uint32_t length = capacity;
    int32_t prepareError = 0, completeError = 0;
    size_t writeLimit = capacity;
    unsigned prepares = 0, writes = 0, completes = 0;

    Descriptor() { bytes.fill(guard); }
    uint64_t getLength() const { return length; }
    int32_t prepare() {
        assert(prepares == 0 && writes == 0 && completes == 0);
        ++prepares;
        return prepareError;
    }
    size_t writeBytes(size_t offset, const void *data, size_t n) {
        assert(prepares == 1 && !prepareError && writes == 0 && completes == 0);
        assert(offset == 0 && n <= length);
        ++writes;
        const size_t written = std::min(n, writeLimit);
        std::memcpy(bytes.data() + 1, data, written);
        return written;
    }
    int32_t complete() {
        assert(prepares == 1 && writes == 1 && completes == 0);
        ++completes;
        return completeError;
    }
    void check(unsigned prepared, unsigned written, size_t used) const {
        assert(prepares == prepared && writes == written && completes == written);
        assert(bytes.front() == guard);
        assert(std::all_of(bytes.begin() + 1 + used, bytes.end(), [](uint8_t b) { return b == guard; }));
    }
};

struct Request {
    const uint64_t *scalarInput = &device;
    uint32_t scalarInputCount = 1, scalarOutputCount = 0;
    uint32_t structureInputSize = 0;
    Descriptor *structureInputDescriptor = nullptr;
    void *structureOutput = nullptr;
    uint32_t structureOutputSize = 0;
    Descriptor *structureOutputDescriptor = nullptr;
    uint32_t structureOutputDescriptorSize = 0;

    explicit Request(Descriptor &d) : structureOutputDescriptor(&d), structureOutputDescriptorSize(capacity) {}
    int32_t query() { return opd2515_aks::getConfiguration(*this, errors); }
};

#if XNU_TARGET_OS_OSX
// Independent fixture for the cf (gracePeriodSet) and gp (GracePeriod) keys
// from 26C5035r AppleKeyStore and UniXNU/AppleKeyStoreState#4.
constexpr uint8_t expected[] = {
    0x31, 0x12, 0x30, 7, 12, 2, 0x63, 0x66, 2, 1, 1,
                0x30, 7, 12, 2, 0x67, 0x70, 2, 1, 0,
};
constexpr uint32_t n = sizeof(expected);

// Strict DER subset for this fixed response: short lengths and one-byte
// non-negative INTEGERs. Consume every nested value, including the outer SET.
using View = std::string_view;
static bool take(View &src, unsigned tag, View &body) {
    if (src.size() < 2 || uint8_t(src[0]) != tag) return false;
    const size_t len = uint8_t(src[1]);
    if (len >= 128 || len > src.size() - 2) return false;
    body = src.substr(2, len);
    src.remove_prefix(2 + len);
    return true;
}

static bool validConfig(const uint8_t *data, size_t len) {
    View input(reinterpret_cast<const char *>(data), len), entries;
    if (!take(input, 0x31, entries) || !input.empty()) return false;
    int flags = -1, gracePeriod = -1;
    while (!entries.empty()) {
        View entry, key, value;
        if (!take(entries, 0x30, entry) || !take(entry, 0x0c, key) ||
            !take(entry, 0x02, value) || !entry.empty() || value.size() != 1) return false;
        if (key == "cf" && flags < 0) flags = uint8_t(value[0]);
        else if (key == "gp" && flags >= 0 && gracePeriod < 0) gracePeriod = uint8_t(value[0]);
        else return false;
    }
    return flags == 1 && gracePeriod == 0;
}

static void testDecoder() {
    assert(validConfig(expected, n));
    for (size_t len = 0; len < n; ++len) assert(!validConfig(expected, len));
    uint8_t bad[n + 9] = {};
    std::memcpy(bad, expected, n);
    bad[1] = 0;
    assert(!validConfig(bad, 2)); // Empty SET
    bad[1] = 9;
    assert(!validConfig(bad, 11)); // Missing gp
    bad[1] = 18;
    bad[17] = 4;
    assert(!validConfig(bad, n)); // OCTET STRING
    bad[17] = 2;
    bad[1] += 9;
    std::memcpy(bad + n, expected + 11, 9);
    assert(!validConfig(bad, sizeof(bad))); // Duplicate gp
}

static void checkOutput(const uint8_t *data, uint32_t size) {
    assert(size == n && validConfig(data, size) && std::memcmp(data, expected, n) == 0);
}

static void testOutputs(uint64_t handle, uint32_t size) {
    Descriptor d;
    d.length = size;
    Request request(d);
    request.scalarInput = &handle;
    request.structureOutputDescriptorSize = size;
    std::array<uint8_t, n + 3> buffer;
    buffer.fill(guard);
    request.structureOutput = buffer.data() + 1;
    request.structureOutputSize = n + 1; // Never fall back to inline when a descriptor exists.
    const bool fits = size >= n;
    assert(request.query() == (fits ? 0 : errors.noSpace));
    d.check(fits, fits, fits ? n : 0);
    if (fits) checkOutput(d.bytes.data() + 1, request.structureOutputDescriptorSize);
    assert(request.structureOutputSize == n + 1);
    assert(std::all_of(buffer.begin(), buffer.end(), [](uint8_t b) { return b == guard; }));

    request.structureOutputDescriptor = nullptr;
    request.structureOutputDescriptorSize = 0;
    request.structureOutputSize = std::min(size, n + 1);
    assert(request.query() == (fits ? 0 : errors.noSpace));
    assert(request.structureOutputDescriptorSize == 0 && buffer.front() == guard);
    if (fits) checkOutput(buffer.data() + 1, request.structureOutputSize);
    assert(std::all_of(buffer.begin() + 1 + (fits ? n : 0), buffer.end(), [](uint8_t b) { return b == guard; }));
}

static void testRejections() {
    Descriptor d;
    Request r(d);
    for (uint32_t count : {0u, 2u, UINT32_MAX}) {
        r.scalarInputCount = count;
        assert(r.query() == errors.badArgument);
    }
    r.scalarInputCount = 1;
    r.scalarInput = nullptr;
    assert(r.query() == errors.badArgument);
    r.scalarInput = &device;
    r.scalarOutputCount = 1;
    assert(r.query() == errors.badArgument);
    r.scalarOutputCount = 0;
    r.structureInputSize = 1;
    assert(r.query() == errors.badArgument);
    r.structureInputSize = 0;
    r.structureInputDescriptor = &d;
    assert(r.query() == errors.badArgument);
    r.structureInputDescriptor = nullptr;
    for (int32_t handle : {INT32_MIN, -501, -7, -6, -5, -4, -2, -1, 0, 1, INT32_MAX}) {
        const uint64_t scalar = static_cast<uint32_t>(handle);
        r.scalarInput = &scalar;
        assert(r.query() == errors.unsupported);
    }
    r.scalarInput = &device;
    assert(r.structureOutputDescriptorSize == capacity);
    r.structureOutputDescriptorSize = n - 1;
    assert(r.query() == errors.noSpace);
    r.structureOutputDescriptorSize = capacity;
    d.length = n - 1;
    assert(r.query() == errors.noSpace);
    r.structureOutputDescriptor = nullptr;
    r.structureOutputSize = n;
    assert(r.query() == errors.noSpace);
    d.check(0, 0, 0);
}

static void testFailures() {
    Descriptor failed;
    failed.prepareError = -42;
    Request r(failed);
    assert(r.query() == -42 && r.structureOutputDescriptorSize == capacity);
    failed.check(1, 0, 0);
    for (uint32_t limit : {0u, n - 1, n}) {
        for (int32_t completeError : {0, -43}) {
            Descriptor d;
            d.writeLimit = limit;
            d.completeError = completeError;
            Request request(d);
            const auto result = limit < n ? errors.vmError : completeError;
            assert(request.query() == result);
            assert(request.structureOutputDescriptorSize == (result ? capacity : n));
            d.check(1, 1, limit);
        }
    }
}
#endif

int main() {
    Descriptor d;
    Request original(d);
#if XNU_TARGET_OS_OSX
    assert(original.query() == 0);
    d.check(1, 1, n);
    checkOutput(d.bytes.data() + 1, original.structureOutputDescriptorSize);
    testDecoder();
    testRejections();
    testFailures();
    for (uint64_t handle : std::array<uint64_t, 3>{device, 0xfffffffdULL, 0x12345678fffffffdULL}) {
        for (uint32_t size : {0u, n - 1, n, n + 1, capacity}) testOutputs(handle, size);
    }
    std::thread workers[4];
    for (auto &worker : workers) worker = std::thread([] {
        for (unsigned i = 0; i < 100; ++i) testOutputs(device, capacity);
    });
    for (auto &worker : workers) worker.join();
    assert(!opd2515_aks::isPerUserStateHandle(-6) && opd2515_aks::isPerUserStateHandle(-501));
    std::puts("PASS: keystore_config_host_test (31/-3/32768, DER, inline, OOL failures, canaries, concurrent)");
#else
    assert(original.query() == errors.unsupported);
    d.check(0, 0, 0);
    assert(opd2515_aks::isPerUserStateHandle(-6) && opd2515_aks::isPerUserStateHandle(-501));
    std::puts("PASS: keystore_config_host_test (non-macOS, unsupported)");
#endif
}
