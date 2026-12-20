// app/launcher_host.h on Apple: the launcher in a Metal view over the game's, Dear ImGui's Metal renderer, AppKit's
// platform backend on macOS and a small touch one on iOS
#import <Metal/Metal.h>
#import <MetalKit/MetalKit.h>
#import <QuartzCore/QuartzCore.h>
#if defined(XBE_IOS)
#import <UIKit/UIKit.h>
#else
#import <AppKit/AppKit.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>
#endif

#include <SDL3/SDL.h>
#include <imgui.h>
#include <backends/imgui_impl_metal.h>
#if !defined(XBE_IOS)
#include <backends/imgui_impl_osx.h>
#endif

#include <algorithm>
#include <chrono>

#include "app/app.h"
#include "app/launcher_host.h"
#include "core/log.h"
#include "platform/apple/app_apple.h"

#if defined(XBE_IOS)
void EtmPickGameFileIos(std::function<void(std::filesystem::path)> chosen);  // files_ios.mm
void EtmPlaceLauncherView(UIView* view);                                     // layout_ios.mm: over the game's rectangle

// the launcher's view: touches are the mouse
@interface EtmLauncherView : MTKView
@end

@implementation EtmLauncherView
- (void)feed:(NSSet<UITouch*>*)touches down:(int)down {
    UITouch* t = touches.anyObject;
    if (!t || !ImGui::GetCurrentContext()) return;
    const CGPoint p = [t locationInView:self];
    ImGuiIO& io = ImGui::GetIO();
    io.AddMouseSourceEvent(ImGuiMouseSource_TouchScreen);
    io.AddMousePosEvent(float(p.x), float(p.y));
    if (down >= 0) io.AddMouseButtonEvent(0, down != 0);
}
- (void)touchesBegan:(NSSet<UITouch*>*)touches withEvent:(UIEvent*)event {
    [self feed:touches down:1];
}
- (void)touchesMoved:(NSSet<UITouch*>*)touches withEvent:(UIEvent*)event {
    [self feed:touches down:-1];
}
- (void)touchesEnded:(NSSet<UITouch*>*)touches withEvent:(UIEvent*)event {
    [self feed:touches down:0];
}
- (void)touchesCancelled:(NSSet<UITouch*>*)touches withEvent:(UIEvent*)event {
    [self feed:touches down:0];
}
@end
#else
@interface EtmLauncherView : MTKView
@end

@implementation EtmLauncherView
- (BOOL)acceptsFirstResponder {
    return YES;
}
- (BOOL)acceptsFirstMouse:(NSEvent*)event {
    return YES;
}
@end
#endif

namespace app::launcher_host {

namespace {

EtmLauncherView* g_view = nil;
id<MTLCommandQueue> g_queue = nil;
ImGuiContext* g_context = nullptr;
std::chrono::steady_clock::time_point g_last;

}  // namespace

bool Open(bool in_game) {
    SDL_Window* window = apple::MainWindow();
    if (!window) return false;
    id<MTLDevice> device = MTLCreateSystemDefaultDevice();
    if (!device) {
        LOGW("launcher: no Metal device");
        return false;
    }
    g_queue = [device newCommandQueue];
    SDL_PropertiesID props = SDL_GetWindowProperties(window);
#if defined(XBE_IOS)
    UIWindow* host = (__bridge UIWindow*)SDL_GetPointerProperty(props, SDL_PROP_WINDOW_UIKIT_WINDOW_POINTER, nullptr);
    UIView* parent = host.rootViewController.view;
    if (!parent) return false;
    g_view = [[EtmLauncherView alloc] initWithFrame:parent.bounds device:device];
    g_view.multipleTouchEnabled = NO;
    [parent addSubview:g_view];
    EtmPlaceLauncherView(g_view);
#else
    NSWindow* host = (__bridge NSWindow*)SDL_GetPointerProperty(props, SDL_PROP_WINDOW_COCOA_WINDOW_POINTER, nullptr);
    NSView* parent = host.contentView;
    if (!parent) return false;
    g_view = [[EtmLauncherView alloc] initWithFrame:parent.bounds device:device];
    g_view.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
    [parent addSubview:g_view positioned:NSWindowAbove relativeTo:nil];
    [host makeFirstResponder:g_view];
#endif
    g_view.colorPixelFormat = MTLPixelFormatBGRA8Unorm;
    g_view.framebufferOnly = YES;
    g_view.paused = YES;
    g_view.enableSetNeedsDisplay = NO;
    g_view.layer.opaque = !in_game;
    g_view.clearColor = MTLClearColorMake(0, 0, 0, in_game ? 0 : 1);

    IMGUI_CHECKVERSION();
    g_context = ImGui::CreateContext();
    ImGui::SetCurrentContext(g_context);
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    ImGui_ImplMetal_Init(device);
#if !defined(XBE_IOS)
    ImGui_ImplOSX_Init(g_view);
#else
    io.BackendPlatformName = "xbe_ios_touch";
#endif
    g_last = std::chrono::steady_clock::now();
    return true;
}

void Close() {
    if (!g_context) return;
    ImGui::SetCurrentContext(g_context);
    ImGui_ImplMetal_Shutdown();
#if !defined(XBE_IOS)
    ImGui_ImplOSX_Shutdown();
#endif
    ImGui::DestroyContext(g_context);
    ImGui::SetCurrentContext(nullptr);
    g_context = nullptr;
    [g_view removeFromSuperview];
    g_view = nil;
    g_queue = nil;
}

bool Pump() { return apple::PumpEvents(false, 0); }

bool Focused() {
#if defined(XBE_IOS)
    return !Suspended();
#else
    return g_view && g_view.window.isKeyWindow;
#endif
}

bool Hidden() {
#if defined(XBE_IOS)
    return Suspended();
#else
    return !g_view || g_view.window.isMiniaturized || !g_view.window.isVisible;
#endif
}

void NewFrame() {
    ImGui_ImplMetal_NewFrame(g_view.currentRenderPassDescriptor);
#if defined(XBE_IOS)
    ImGuiIO& io = ImGui::GetIO();
    const CGSize size = g_view.bounds.size;
    const float scale = float(g_view.contentScaleFactor);
    io.DisplaySize = ImVec2(float(size.width), float(size.height));
    io.DisplayFramebufferScale = ImVec2(scale, scale);
    const auto now = std::chrono::steady_clock::now();
    io.DeltaTime = std::max(std::chrono::duration<float>(now - g_last).count(), 1e-4f);
    g_last = now;
#else
    ImGui_ImplOSX_NewFrame(g_view);
#endif
}

bool Render(bool opaque) {
    @autoreleasepool {
        MTLRenderPassDescriptor* pass = g_view.currentRenderPassDescriptor;
        id<CAMetalDrawable> drawable = g_view.currentDrawable;
        if (!pass || !drawable) return true;  // no drawable this time round (hidden, resizing)
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, opaque ? 1 : 0);
        id<MTLCommandBuffer> commands = [g_queue commandBuffer];
        id<MTLRenderCommandEncoder> encoder = [commands renderCommandEncoderWithDescriptor:pass];
        ImGui_ImplMetal_RenderDrawData(ImGui::GetDrawData(), commands, encoder);
        [encoder endEncoding];
        [commands presentDrawable:drawable];
        [commands commit];
        [g_view draw];  // MTKView lets go of this frame's drawable
    }
    return true;
}

ImFont* LoadFont(bool mono, float size) {
    const std::filesystem::path path =
        ResourceDir() / (mono ? "JetBrainsMono-Regular.ttf" : "BarlowSemiCondensed-SemiBold.ttf");
    std::error_code ec;
    ImFontAtlas* atlas = ImGui::GetIO().Fonts;
    if (std::filesystem::exists(path, ec))
        if (ImFont* f = atlas->AddFontFromFileTTF(path.c_str(), size)) return f;
    LOGW("launcher: font %s missing", path.filename().c_str());
    return atlas->AddFontDefault();
}

void PickGameFile(std::function<void(std::filesystem::path)> chosen) {
#if defined(XBE_IOS)
    EtmPickGameFileIos(std::move(chosen));
#else
    @autoreleasepool {
        NSOpenPanel* panel = [NSOpenPanel openPanel];
        panel.title = @"Choose Enter the Matrix (Xbox, USA, Rev 1)";
        panel.canChooseFiles = YES;
        panel.canChooseDirectories = YES;
        panel.allowsMultipleSelection = NO;
        UTType* iso = [UTType typeWithFilenameExtension:@"iso"];
        UTType* xbe = [UTType typeWithFilenameExtension:@"xbe"];
        NSMutableArray<UTType*>* types = [NSMutableArray arrayWithObject:UTTypeFolder];
        if (iso) [types addObject:iso];
        if (xbe) [types addObject:xbe];
        panel.allowedContentTypes = types;
        if ([panel runModal] == NSModalResponseOK && panel.URL)
            chosen(std::filesystem::path(panel.URL.path.UTF8String));
    }
#endif
}

void OpenFolder(const std::filesystem::path& dir) {
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    @autoreleasepool {
        NSString* path = [NSString stringWithUTF8String:dir.c_str()];
#if defined(XBE_IOS)
        // the Files app at this folder
        NSURL* url = [NSURL URLWithString:[@"shareddocuments://" stringByAppendingString:
                                               [path stringByAddingPercentEncodingWithAllowedCharacters:
                                                         NSCharacterSet.URLPathAllowedCharacterSet]]];
        if (url) [UIApplication.sharedApplication openURL:url options:@{} completionHandler:nil];
#else
        [NSWorkspace.sharedWorkspace openURL:[NSURL fileURLWithPath:path isDirectory:YES]];
#endif
    }
}

Screen ReadScreen() {
#if !defined(XBE_IOS)
    // the display's own mode: the window may still be on its way to fullscreen
    if (const SDL_DisplayMode* m = SDL_GetDesktopDisplayMode(SDL_GetDisplayForWindow(apple::MainWindow())))
        return {uint32_t(m->w * m->pixel_density), uint32_t(m->h * m->pixel_density), ScreenRefreshRate()};
#endif
    const Mode d = Drawable();
    return {d.width, d.height, ScreenRefreshRate()};
}

std::vector<std::pair<uint32_t, uint32_t>> Modes() {
    std::vector<std::pair<uint32_t, uint32_t>> m;
    int count = 0;
    SDL_DisplayMode** modes = SDL_GetFullscreenDisplayModes(SDL_GetDisplayForWindow(apple::MainWindow()), &count);
    for (int i = 0; modes && i < count; i++)
        if (modes[i]->w >= 800 && modes[i]->h >= 600) m.emplace_back(uint32_t(modes[i]->w), uint32_t(modes[i]->h));
    SDL_free(modes);
    std::sort(m.begin(), m.end(), [](auto& a, auto& b) { return a.first * a.second < b.first * b.second; });
    m.erase(std::unique(m.begin(), m.end()), m.end());
    return m;
}

}  // namespace app::launcher_host
