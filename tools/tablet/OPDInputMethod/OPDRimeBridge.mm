// SPDX-License-Identifier: BSD-2-Clause-Patent
// Objective-C++ bridge wrapping librime C API (rime_api.h) for OPDInputMethod.app.

#import "OPDRimeBridge.h"
#include <rime_api.h>
#include <string>

@implementation OPDRimeState
- (instancetype)init {
    self = [super init];
    if (self) {
        _preedit = @"";
        _candidates = @[];
        _isLastPage = YES;
    }
    return self;
}
@end

@implementation OPDRimeBridge {
    NSString *_sharedDir;
    NSString *_userDir;
    NSString *_logDir;
    RimeApi *_api;
    RimeSessionId _session;
    BOOL _started;
}

- (instancetype)initWithSharedDataDir:(NSString *)sharedDir
                          userDataDir:(NSString *)userDir
                               logDir:(NSString *)logDir {
    self = [super init];
    if (self) {
        _sharedDir = [sharedDir copy];
        _userDir = [userDir copy];
        _logDir = [logDir copy];
        _api = rime_get_api();
        _session = 0;
        _started = NO;
    }
    return self;
}

- (void)dealloc {
    [self shutdown];
}

- (BOOL)start {
    if (_started) return YES;
    if (!_api) return NO;

    NSFileManager *fm = [NSFileManager defaultManager];
    [fm createDirectoryAtPath:_userDir withIntermediateDirectories:YES attributes:nil error:nil];
    [fm createDirectoryAtPath:_logDir withIntermediateDirectories:YES attributes:nil error:nil];

    RIME_STRUCT(RimeTraits, traits);
    traits.shared_data_dir = _sharedDir.fileSystemRepresentation;
    traits.user_data_dir = _userDir.fileSystemRepresentation;
    traits.log_dir = _logDir.fileSystemRepresentation;
    traits.distribution_name = "OPDInputMethod";
    traits.distribution_code_name = "OPDRime";
    traits.distribution_version = "1.0";
    traits.app_name = "rime.opd";
    NSString *pluginDir = [[_sharedDir stringByDeletingLastPathComponent] stringByAppendingPathComponent:@"Frameworks/rime-plugins"];
    if ([fm fileExistsAtPath:pluginDir]) {
        traits.modules = nullptr;
        traits.user_data_dir = _userDir.fileSystemRepresentation;
        // Rime searches shared_data_dir / prebuilt / plugins if configured via env or rime-plugins
        setenv("RIME_PLUGINS_DIR", pluginDir.fileSystemRepresentation, 1);
    }

    _api->setup(&traits);
    _api->initialize(&traits);
    _api->start_maintenance(false);
    _api->join_maintenance_thread();

    _session = _api->create_session();
    if (_session == 0) {
        _api->finalize();
        return NO;
    }
    _started = YES;
    return YES;
}

- (void)shutdown {
    if (!_started || !_api) return;
    if (_session != 0) {
        _api->destroy_session(_session);
        _session = 0;
    }
    _api->finalize();
    _started = NO;
}

- (BOOL)selectSchema:(NSString *)schemaID {
    if (!_started || !_api || _session == 0) return NO;
    return _api->select_schema(_session, schemaID.UTF8String) ? YES : NO;
}

- (nullable NSString *)consumeCommitText {
    if (!_api || _session == 0) return nil;
    RIME_STRUCT(RimeCommit, commit);
    NSString *result = nil;
    if (_api->get_commit(_session, &commit) && commit.text) {
        result = [NSString stringWithUTF8String:commit.text];
    }
    _api->free_commit(&commit);
    return result;
}

- (OPDRimeState *)snapshotStateWithCommit:(nullable NSString *)commit {
    OPDRimeState *st = [[OPDRimeState alloc] init];
    st.commitText = commit;
    if (!_started || !_api || _session == 0) return st;

    RIME_STRUCT(RimeStatus, status);
    if (_api->get_status(_session, &status)) {
        st.isComposing = status.is_composing ? YES : NO;
        st.isAsciiMode = status.is_ascii_mode ? YES : NO;
    }
    _api->free_status(&status);

    RIME_STRUCT(RimeContext, ctx);
    if (_api->get_context(_session, &ctx)) {
        if (ctx.composition.length > 0 && ctx.composition.preedit) {
            st.preedit = [NSString stringWithUTF8String:ctx.composition.preedit] ?: @"";
            st.caretIndex = ctx.composition.cursor_pos;
        }
        st.pageNo = ctx.menu.page_no;
        st.isLastPage = ctx.menu.is_last_page ? YES : NO;
        st.highlightedIndex = ctx.menu.highlighted_candidate_index;
        NSMutableArray<NSString *> *arr = [NSMutableArray arrayWithCapacity:(NSUInteger)ctx.menu.num_candidates];
        for (int i = 0; i < ctx.menu.num_candidates; i++) {
            const char *txt = ctx.menu.candidates[i].text;
            if (txt) {
                NSString *s = [NSString stringWithUTF8String:txt];
                if (s) [arr addObject:s];
            }
        }
        st.candidates = arr;
    }
    _api->free_context(&ctx);
    return st;
}

- (BOOL)processKeyCode:(int)keyCode modifiers:(int)modifiers state:(OPDRimeState **)outState {
    if (!_started || !_api || _session == 0) return NO;
    Bool handled = _api->process_key(_session, keyCode, modifiers);
    NSString *commit = [self consumeCommitText];
    if (outState) {
        *outState = [self snapshotStateWithCommit:commit];
    }
    return handled ? YES : NO;
}

- (BOOL)selectCandidateOnCurrentPage:(NSUInteger)index state:(OPDRimeState **)outState {
    if (!_started || !_api || _session == 0) return NO;
    Bool ok = _api->select_candidate_on_current_page(_session, (size_t)index);
    NSString *commit = [self consumeCommitText];
    if (outState) {
        *outState = [self snapshotStateWithCommit:commit];
    }
    return ok ? YES : NO;
}

- (BOOL)changePage:(BOOL)backward state:(OPDRimeState **)outState {
    if (!_started || !_api || _session == 0) return NO;
    Bool ok = _api->change_page(_session, backward ? True : False);
    NSString *commit = [self consumeCommitText];
    if (outState) {
        *outState = [self snapshotStateWithCommit:commit];
    }
    return ok ? YES : NO;
}

- (BOOL)commitComposition:(OPDRimeState **)outState {
    if (!_started || !_api || _session == 0) return NO;
    Bool ok = _api->commit_composition(_session);
    NSString *commit = [self consumeCommitText];
    if (outState) {
        *outState = [self snapshotStateWithCommit:commit];
    }
    return ok ? YES : NO;
}

- (void)clearComposition {
    if (!_started || !_api || _session == 0) return;
    _api->clear_composition(_session);
}

- (void)setAsciiMode:(BOOL)ascii {
    if (!_started || !_api || _session == 0) return;
    _api->set_option(_session, "ascii_mode", ascii ? True : False);
}

@end
