// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host-side real-source Swift unit tests for OPDLogSanitizer.swift:
//   1. Key-value secrets, SSID/BSSID, inline Wi-Fi diag formats, hardware serials, and emails
//   2. Cross-platform home paths (macOS /Users while preserving /Users/Shared, Linux /home, Windows X:\Users & X:/Users)
//   3. IPv6 redaction (link-local with/without zone, RFC 4291 fe80::/10, compressed, IPv4-mapped, expanded, trailing dot)
//   4. Non-IPv6 colon tokens preserved (timestamps, versions, short ratios) & MAC / IPv4 redaction (preserving 127.0.0.1 / 0.0.0.0)
//   5. Multi-line & mixed diagnostic log redaction and empty-input handling

import Foundation

private var failures = 0

private func check(_ cond: Bool, _ msg: String, file: StaticString = #file, line: UInt = #line) {
    if !cond {
        fputs("FAIL [\(file):\(line)]: \(msg)\n", stderr)
        failures += 1
    }
}

private func checkEqual(_ actual: String, _ expected: String, _ label: String, file: StaticString = #file, line: UInt = #line) {
    if actual != expected {
        fputs("FAIL [\(file):\(line)]: \(label)\n  actual:   \(actual)\n  expected: \(expected)\n", stderr)
        failures += 1
    }
}

@main
struct LogSanitizerSwiftTest {
    static func main() {
        testEmptyAndPreserved()
        testSecretsSsidSerialsAndEmails()
        testHostHomePaths()
        testIPv6Redaction()
        testMacAndIPv4Redaction()
        testMixedDiagLog()

        if failures > 0 {
            fputs("FAILED: log_sanitizer_swift_test (\(failures) failures)\n", stderr)
            exit(1)
        }
        print("PASS: log_sanitizer_swift_test (6/6 suites: secrets/SSID + home paths + IPv6 + MAC/IPv4 + mixed log 100% GREEN)")
    }

    private static func testEmptyAndPreserved() {
        checkEqual(OPDLogSanitizer.sanitize(""), "", "empty string")
        checkEqual(
            OPDLogSanitizer.sanitize("time=12:34:56.789 kernel=27.3 ratio=16:9 status=OK"),
            "time=12:34:56.789 kernel=27.3 ratio=16:9 status=OK",
            "preserve timestamps, versions, and ratios"
        )
        checkEqual(
            OPDLogSanitizer.sanitize("smmu_err=0 fault_mask=0x0 cb3_fsr=0x400"),
            "smmu_err=0 fault_mask=0x0 cb3_fsr=0x400",
            "preserve kernel diagnostic tokens"
        )
        checkEqual(
            OPDLogSanitizer.sanitize("foo::bar Baz::qux 0xdead:beef"),
            "foo::bar Baz::qux 0xdead:beef",
            "preserve C++/Swift scope tokens and hex non-addresses"
        )
    }

    private static func testSecretsSsidSerialsAndEmails() {
        checkEqual(
            OPDLogSanitizer.sanitize("psk=\"hunter2\" api_key=sk_test_123 token:'abc'"),
            "psk=<REDACTED> api_key=<REDACTED> token:<REDACTED>",
            "key-value secrets"
        )
        checkEqual(
            OPDLogSanitizer.sanitize("ssid=\"Lab Wi-Fi\" BSSID:aa:bb:cc:dd:ee:ff"),
            "ssid=<REDACTED> BSSID:<REDACTED>",
            "SSID and BSSID key-value"
        )
        checkEqual(
            OPDLogSanitizer.sanitize("#1:STA/5180@80(ch36)'MyHomeNet'"),
            "#1:STA/5180@80(ch36)'<SSID>'",
            "inline wifi_diag scan SSID"
        )
        checkEqual(
            OPDLogSanitizer.sanitize("JOIN: 'OfficeNet' Link UP (OfficeNet, 5180 MHz)"),
            "JOIN: '<SSID>' Link UP (<SSID>, 5180 MHz)",
            "inline JOIN and Link UP SSID"
        )
        checkEqual(
            OPDLogSanitizer.sanitize("ro.boot.serialno=LAB0001234 ecid=0x0123456789ABCDEF"),
            "ro.boot.serialno=<REDACTED> ecid=<REDACTED>",
            "hardware serials"
        )
        checkEqual(
            OPDLogSanitizer.sanitize("account=fixture.owner@example.com"),
            "account=<EMAIL>",
            "email / Apple ID"
        )
    }

    private static func testHostHomePaths() {
        let cases: [(String, String, String)] = [
            ("macOS user home", "repo=/Users/fixture-owner/src/opd", "repo=/Users/<user>/src/opd"),
            ("macOS Shared preserved", "repo=/Users/Shared/opd", "repo=/Users/Shared/opd"),
            ("Linux user home", "tool=/home/fixture-owner/bin/ssh", "tool=/home/<user>/bin/ssh"),
            ("Windows backslash with space", #"repo=C:\Users\Fixture Owner\Projects\opd"#, #"repo=C:\Users\<user>\Projects\opd"#),
            ("Windows forward slash with space", "repo=C:/Users/Fixture Owner/Projects/opd", "repo=C:/Users/<user>/Projects/opd"),
            ("Windows home end of line", #"HOME=D:\Users\FixtureOwner"#, #"HOME=D:\Users\<user>"#),
        ]
        for (label, raw, expected) in cases {
            checkEqual(OPDLogSanitizer.sanitize(raw), expected, label)
        }
    }

    private static func testIPv6Redaction() {
        let cases: [(String, String, String)] = [
            ("compressed global", "address=[2001:db8::1234]", "address=[<IPV6>]"),
            ("expanded global", "address=[2001:db8:0:0:abcd:0:0:1]", "address=[<IPV6>]"),
            ("IPv4-mapped", "address=[::ffff:192.0.2.10]", "address=[<IPV6>]"),
            ("trailing period", "remote 2001:db8::1.", "remote <IPV6>."),
            ("link-local with zone", "address=[fe80::abcd:1234%en5]", "address=[<LINK_LOCAL_V6%en5>]"),
            ("link-local without zone", "address=[fe80::1]", "address=[<LINK_LOCAL_V6>]"),
            ("link-local fe80::/10 upper range", "address=[febf::42%awdl0]", "address=[<LINK_LOCAL_V6%awdl0>]"),
            ("link-local with zone and trailing period", "peer fe80::1%en0.", "peer <LINK_LOCAL_V6%en0>."),
            ("full uncompressed link-local", "addr=fe80:0000:0000:0000:0000:0000:0000:0001%en1", "addr=<LINK_LOCAL_V6%en1>"),
            ("loopback IPv6", "peer=[::1]", "peer=[<IPV6>]"),
            ("address with port", "http://[2001:db8::1]:8080/status", "http://[<IPV6>]:8080/status"),
        ]
        for (label, raw, expected) in cases {
            checkEqual(OPDLogSanitizer.sanitize(raw), expected, label)
        }
    }

    private static func testMacAndIPv4Redaction() {
        checkEqual(
            OPDLogSanitizer.sanitize("mac=aa:bb:cc:dd:ee:ff dash=01-23-45-67-89-AB"),
            "mac=<MAC> dash=<MAC>",
            "MAC addresses"
        )
        checkEqual(
            OPDLogSanitizer.sanitize("lan=192.0.2.10 priv=192.168.1.50 corp=10.0.0.2 rfc1918=172.16.4.9"),
            "lan=<IP> priv=<LAN_IP> corp=<LAN_IP> rfc1918=<LAN_IP>",
            "public and private IPv4"
        )
        checkEqual(
            OPDLogSanitizer.sanitize("loop=127.0.0.1 any=0.0.0.0"),
            "loop=127.0.0.1 any=0.0.0.0",
            "preserve 127.0.0.1 and 0.0.0.0"
        )
    }

    private static func testMixedDiagLog() {
        let raw = """
        2026-12-21 12:34:56.789 [wifi] Link UP (FixtureHome, 5180 MHz) mac=12:34:56:78:9a:bc
        peer=2001:db8::42 local=fe80::1%en0 mapped=::ffff:198.51.100.7 src=203.0.113.5
        user=fixture.owner@example.com path=/home/fixture-owner/opd win=C:\\Users\\Fixture Owner\\opd
        """
        let expected = """
        2026-12-21 12:34:56.789 [wifi] Link UP (<SSID>, 5180 MHz) mac=<MAC>
        peer=<IPV6> local=<LINK_LOCAL_V6%en0> mapped=<IPV6> src=<IP>
        user=<EMAIL> path=/home/<user>/opd win=C:\\Users\\<user>\\opd
        """
        checkEqual(OPDLogSanitizer.sanitize(raw), expected, "mixed multi-line diagnostic log")
        check(!OPDLogSanitizer.sanitize(raw).contains("fixture-owner"), "no leaked Linux username")
        check(!OPDLogSanitizer.sanitize(raw).contains("Fixture Owner"), "no leaked Windows username")
        check(!OPDLogSanitizer.sanitize(raw).contains("2001:db8::42"), "no leaked compressed IPv6")
    }
}
