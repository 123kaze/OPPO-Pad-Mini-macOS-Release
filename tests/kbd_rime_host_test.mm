// SPDX-License-Identifier: BSD-2-Clause-Patent
// Real-source host test against bundled librime + rime-ice (雾凇拼音).
#import <Foundation/Foundation.h>
#import "../tools/tablet/OPDInputMethod/OPDRimeBridge.h"
#include <algorithm>
#include <chrono>
#include <iostream>
#include <vector>

static void check(bool cond, const char *msg) {
    if (!cond) {
        std::cerr << "FAIL: " << msg << std::endl;
        exit(1);
    }
}

static OPDRimeState *typeAscii(OPDRimeBridge *bridge, const std::string &s, std::vector<double> &latMs) {
    OPDRimeState *st = nil;
    for (char ch : s) {
        auto t0 = std::chrono::steady_clock::now();
        [bridge processKeyCode:(int)(unsigned char)ch modifiers:0 state:&st];
        auto t1 = std::chrono::steady_clock::now();
        latMs.push_back(std::chrono::duration<double, std::milli>(t1 - t0).count());
    }
    return st;
}

int main(int argc, const char **argv) {
    @autoreleasepool {
        if (argc < 2) {
            std::cerr << "Usage: kbd_rime_host_test <SharedSupportDir>" << std::endl;
            return 2;
        }
        NSString *sharedDir = [NSString stringWithUTF8String:argv[1]];
        NSString *userDir = @"/tmp/opd-rime-test-user";
        NSString *logDir = @"/tmp/opd-rime-test-logs";
        NSFileManager *fm = [NSFileManager defaultManager];
        [fm removeItemAtPath:userDir error:nil];
        [fm createDirectoryAtPath:userDir withIntermediateDirectories:YES attributes:nil error:nil];
        NSString *customSrc = [sharedDir stringByAppendingPathComponent:@"default.custom.yaml"];
        if ([fm fileExistsAtPath:customSrc]) {
            [fm copyItemAtPath:customSrc toPath:[userDir stringByAppendingPathComponent:@"default.custom.yaml"] error:nil];
        }
        NSString *buildSrc = [sharedDir stringByAppendingPathComponent:@"build"];
        if ([fm fileExistsAtPath:buildSrc]) {
            [fm copyItemAtPath:buildSrc toPath:[userDir stringByAppendingPathComponent:@"build"] error:nil];
        }

        OPDRimeBridge *bridge = [[OPDRimeBridge alloc] initWithSharedDataDir:sharedDir
                                                                 userDataDir:userDir
                                                                      logDir:logDir];
        auto tStart = std::chrono::steady_clock::now();
        check([bridge start], "Rime bridge failed to start");
        check([bridge selectSchema:@"rime_ice"], "Failed to select rime_ice schema");
        double bootMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tStart).count();

        std::vector<double> latMs;
        auto checkWord = [&](const std::string &pinyin, NSString *expected) {
            [bridge clearComposition];
            OPDRimeState *st = typeAscii(bridge, pinyin, latMs);
            check(st != nil && st.isComposing, ("Not composing for " + pinyin).c_str());
            check(st.candidates.count > 0, ("No candidates for " + pinyin).c_str());
            BOOL found = NO;
            for (NSString *c in st.candidates) {
                if ([c isEqualToString:expected]) { found = YES; break; }
            }
            if (!found) {
                std::cerr << "FAIL: pinyin='" << pinyin << "' expected='" << expected.UTF8String
                          << "' top3=";
                for (NSUInteger i = 0; i < std::min<NSUInteger>(5, st.candidates.count); i++) {
                    std::cerr << st.candidates[i].UTF8String << " ";
                }
                std::cerr << std::endl;
                exit(1);
            }
        };

        checkWord("nihao", @"你好");
        checkWord("zhongguo", @"中国");
        checkWord("jintiantianqizhenhao", @"今天天气真好");
        checkWord("shijie", @"世界");
        checkWord("ceshi", @"测试");
        checkWord("pingguo", @"苹果");

        // Backspace editing: nihaox + BS -> 你好
        [bridge clearComposition];
        OPDRimeState *st = typeAscii(bridge, "nihaox", latMs);
        [bridge processKeyCode:0xff08 modifiers:0 state:&st]; // BackSpace
        check(st.candidates.count > 0 && [st.candidates[0] isEqualToString:@"你好"], "Backspace editing failed");

        // Page change
        OPDRimeState *stPage = nil;
        BOOL paged = [bridge changePage:NO state:&stPage];
        check(paged && stPage.pageNo == 1 && stPage.candidates.count > 0, "Page change failed");
        [bridge changePage:YES state:&stPage];
        check(stPage.pageNo == 0, "Page back failed");

        // Select candidate 0 -> atomic commit
        OPDRimeState *stCommit = nil;
        BOOL sel = [bridge selectCandidateOnCurrentPage:0 state:&stCommit];
        check(sel && [stCommit.commitText isEqualToString:@"你好"] && !stCommit.isComposing, "Candidate commit failed");

        // ASCII mode toggle
        [bridge setAsciiMode:YES];
        OPDRimeState *stAsc = nil;
        BOOL handled = [bridge processKeyCode:'a' modifiers:0 state:&stAsc];
        check(!handled || (stAsc && stAsc.isAsciiMode && !stAsc.isComposing), "ASCII mode failed");
        [bridge setAsciiMode:NO];

        std::sort(latMs.begin(), latMs.end());
        double p50 = latMs[latMs.size() / 2];
        double p95 = latMs[(size_t)(latMs.size() * 0.95)];
        check(p95 < 25.0, "P95 latency too high");

        [bridge shutdown];
        std::cout << "PASS: kbd_rime_host_test (6/6 phrases + BS + paging + commit + ASCII, boot="
                  << (int)bootMs << "ms, p50=" << p50 << "ms, p95=" << p95 << "ms)" << std::endl;
    }
    return 0;
}
