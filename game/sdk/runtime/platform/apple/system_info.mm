// app::LogSystem on Apple: the log's opening lines, what the game runs on and with which settings
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <sys/sysctl.h>

#include <ctime>
#include <string>

#include "app/app.h"
#include "core/log.h"
#include "image_symbols.h"

namespace app {

namespace {

std::string Sysctl(const char* name) {
    char text[256] = {};
    size_t size = sizeof(text) - 1;
    if (sysctlbyname(name, text, &size, nullptr, 0) != 0) return "unknown";
    return text;
}

}  // namespace

void LogSystem() {
    std::time_t now = std::time(nullptr);
    char date[32] = {};
    std::strftime(date, sizeof(date), "%Y-%m-%d %H:%M:%S", std::localtime(&now));
    LOGR("%ls (%s), %s", kGame.title, IMAGE_XBE, date);
    LOGR("Path: %s", ExeDir().c_str());
    @autoreleasepool {
        NSProcessInfo* info = NSProcessInfo.processInfo;
#if defined(XBE_IOS)
        LOGR("Model: %s", Sysctl("hw.machine").c_str());  // iPhone19,4
#else
        LOGR("Model: %s", Sysctl("hw.model").c_str());  // Mac16,10
#endif
        LOGR("OS: %s", info.operatingSystemVersionString.UTF8String);
        LOGR("CPU: %s (%lu threads)", Sysctl("machdep.cpu.brand_string").c_str(), (unsigned long)info.activeProcessorCount);
        LOGR("RAM: %.1f GB", double(info.physicalMemory) / 1073741824.0);
        id<MTLDevice> gpu = MTLCreateSystemDefaultDevice();
        LOGR("GPU 1: %s", gpu ? gpu.name.UTF8String : "none");
    }
    Mode desk = Desktop();
    LOGR("Desktop: %ux%u", desk.width, desk.height);
    LogSettings();
}

}  // namespace app
