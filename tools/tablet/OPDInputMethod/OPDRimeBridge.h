// SPDX-License-Identifier: BSD-2-Clause-Patent
// Objective-C++ bridge wrapping librime (Rime 1.18+) for OPDInputMethod.app (Phase 1 A1).

#import <Foundation/Foundation.h>

NS_ASSUME_NONNULL_BEGIN

@interface OPDRimeState : NSObject
@property (nonatomic, assign) BOOL isComposing;
@property (nonatomic, assign) BOOL isAsciiMode;
@property (nonatomic, copy) NSString *preedit;
@property (nonatomic, assign) NSInteger caretIndex;
@property (nonatomic, copy) NSArray<NSString *> *candidates;
@property (nonatomic, assign) NSInteger highlightedIndex;
@property (nonatomic, assign) NSInteger pageNo;
@property (nonatomic, assign) BOOL isLastPage;
@property (nonatomic, copy, nullable) NSString *commitText;
@end

@interface OPDRimeBridge : NSObject
- (instancetype)initWithSharedDataDir:(NSString *)sharedDir
                          userDataDir:(NSString *)userDir
                               logDir:(NSString *)logDir;
- (BOOL)start;
- (void)shutdown;
- (BOOL)selectSchema:(NSString *)schemaID;
- (BOOL)processKeyCode:(int)keyCode modifiers:(int)modifiers state:(OPDRimeState * _Nullable * _Nullable)outState;
- (BOOL)selectCandidateOnCurrentPage:(NSUInteger)index state:(OPDRimeState * _Nullable * _Nullable)outState;
- (BOOL)changePage:(BOOL)backward state:(OPDRimeState * _Nullable * _Nullable)outState;
- (BOOL)commitComposition:(OPDRimeState * _Nullable * _Nullable)outState;
- (void)clearComposition;
- (void)setAsciiMode:(BOOL)ascii;
- (OPDRimeState *)snapshotStateWithCommit:(nullable NSString *)commit;
@end

NS_ASSUME_NONNULL_END
