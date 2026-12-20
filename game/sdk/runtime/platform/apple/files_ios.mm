// iOS: the Files picker for LOAD GAME FILE, and the bookmark that keeps a game file outside the app's folder readable
// from one run to the next
#import <UIKit/UIKit.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>

#include <SDL3/SDL.h>

#include <cctype>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <system_error>

#include "app/app.h"
#include "core/log.h"
#include "platform/apple/app_apple.h"
#include "platform/apple/files_ios.h"

@interface EtmPickerDelegate : NSObject <UIDocumentPickerDelegate>
@property(nonatomic, copy) void (^done)(NSURL* url);
@end

@implementation EtmPickerDelegate
- (void)documentPicker:(UIDocumentPickerViewController*)picker didPickDocumentsAtURLs:(NSArray<NSURL*>*)urls {
    if (self.done) self.done(urls.firstObject);
}
- (void)documentPickerWasCancelled:(UIDocumentPickerViewController*)picker {
    if (self.done) self.done(nil);
}
@end

namespace {

namespace fs = std::filesystem;

NSURL* g_scoped = nil;            // the bookmarked item, its access kept for the life of the process
EtmPickerDelegate* g_delegate = nil;  // the open picker's

fs::path BookmarkFile() { return app::ExeDir() / "game_bookmark.bin"; }

NSString* Ns(const fs::path& p) { return [NSString stringWithUTF8String:p.c_str()]; }

void Keep(NSURL* url) {
    if (g_scoped && [g_scoped isEqual:url]) return;
    if (g_scoped) [g_scoped stopAccessingSecurityScopedResource];
    [url startAccessingSecurityScopedResource];
    g_scoped = url;
}

void SaveBookmark(NSURL* url) {
    NSError* error = nil;
    NSData* data = [url bookmarkDataWithOptions:0 includingResourceValuesForKeys:nil relativeToURL:nil error:&error];
    if (!data || ![data writeToFile:Ns(BookmarkFile()) atomically:YES])
        LOGW("files: the choice is not kept for the next run: %s", error.localizedDescription.UTF8String ?: "write failed");
}

bool IsIso(const fs::path& p) {
    std::string ext = p.extension().string();
    for (char& c : ext) c = char(std::tolower(static_cast<unsigned char>(c)));
    return ext == ".iso";
}

// a folder: its first disc image of the right game, else its first disc image, else the folder when it is an
// extracted copy (default.xbe)
fs::path GameIn(const fs::path& dir) {
    std::error_code ec;
    fs::path first_iso;
    for (fs::directory_iterator it(dir, ec); !ec && it != fs::directory_iterator(); it.increment(ec)) {
        const fs::path& p = it->path();
        if (!IsIso(p)) continue;
        if (app::CheckGamePath(p).state == 1) return p;
        if (first_iso.empty()) first_iso = p;
    }
    if (!first_iso.empty()) return first_iso;
    return fs::exists(dir / "default.xbe", ec) ? dir : fs::path{};
}

}  // namespace

void EtmPickGameFileIos(std::function<void(fs::path)> chosen) {
    @autoreleasepool {
        SDL_PropertiesID props = SDL_GetWindowProperties(app::apple::MainWindow());
        UIWindow* window = (__bridge UIWindow*)SDL_GetPointerProperty(props, SDL_PROP_WINDOW_UIKIT_WINDOW_POINTER, nullptr);
        UIViewController* root = window.rootViewController;
        while (root.presentedViewController) root = root.presentedViewController;
        if (!root) return;
        NSMutableArray<UTType*>* types = [NSMutableArray arrayWithObject:UTTypeFolder];
        if (UTType* iso = [UTType typeWithFilenameExtension:@"iso"]) [types addObject:iso];
        [types addObject:UTTypeData];
        UIDocumentPickerViewController* picker =
            [[UIDocumentPickerViewController alloc] initForOpeningContentTypes:types asCopy:NO];
        picker.allowsMultipleSelection = NO;
        g_delegate = [EtmPickerDelegate new];
        auto shared = std::make_shared<std::function<void(fs::path)>>(std::move(chosen));
        g_delegate.done = ^(NSURL* url) {
            g_delegate = nil;
            if (!url) return;
            Keep(url);
            const fs::path path(url.path.UTF8String);
            std::error_code ec;
            const fs::path game = fs::is_directory(path, ec) ? GameIn(path) : path;
            if (game.empty()) {
                LOGW("files: no disc image in %s", path.c_str());
                (*shared)(path);  // the launcher says what is wrong with it
                return;
            }
            SaveBookmark(url);
            (*shared)(game);
        };
        picker.delegate = g_delegate;
        [root presentViewController:picker animated:YES completion:nil];
    }
}

namespace platform {

fs::path ResolveGameBookmark() {
    @autoreleasepool {
        if (g_scoped) return fs::path(g_scoped.path.UTF8String);
        NSData* data = [NSData dataWithContentsOfFile:Ns(BookmarkFile())];
        if (!data) return {};
        BOOL stale = NO;
        NSError* error = nil;
        NSURL* url = [NSURL URLByResolvingBookmarkData:data options:0 relativeToURL:nil bookmarkDataIsStale:&stale
                                                 error:&error];
        if (!url) {
            LOGW("files: the chosen game file is gone: %s", error.localizedDescription.UTF8String ?: "unknown");
            return {};
        }
        Keep(url);
        if (stale) SaveBookmark(url);
        return fs::path(url.path.UTF8String);
    }
}

bool InGameBookmark(const fs::path& path, std::string& rest) {
    const fs::path base = ResolveGameBookmark();
    if (base.empty()) return false;
    std::error_code ec;
    const fs::path rel = fs::relative(fs::weakly_canonical(path, ec), fs::weakly_canonical(base, ec), ec);
    if (ec || rel.empty() || *rel.begin() == "..") return false;
    rest = rel == "." ? std::string() : rel.string();
    return true;
}

}  // namespace platform
