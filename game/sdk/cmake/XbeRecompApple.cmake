# Apple (macOS, iOS, iPadOS; arm64): the recompiled code is generated on this Mac (scripts/apple/prepare_game.sh) and
# linked into the app; the renderer is the Vulkan backend on MoltenVK with glslang compiling its HLSL.
include_guard(GLOBAL)

get_filename_component(XBE_GAME_DIR ${CMAKE_CURRENT_SOURCE_DIR} ABSOLUTE)
set(XBE_DEPS_DIR ${XBE_GAME_DIR}/out/deps)

if(XBE_TOOLS_ONLY)
    # hdpack_bake: PNG to ASTC, the static NEON encoder only
    set(ASTCENC_UNIVERSAL_BUILD OFF CACHE BOOL "" FORCE)
    set(ASTCENC_ISA_NEON ON CACHE BOOL "" FORCE)
    set(ASTCENC_CLI OFF CACHE BOOL "" FORCE)
    set(ASTCENC_SHAREDLIB OFF CACHE BOOL "" FORCE)
    set(ASTCENC_UNITTEST OFF CACHE BOOL "" FORCE)
    set(ASTCENC_WERROR OFF CACHE BOOL "" FORCE)
    FetchContent_Declare(astcenc GIT_REPOSITORY https://github.com/ARM-software/astc-encoder.git GIT_TAG 5.7.1
        GIT_SHALLOW TRUE)
    FetchContent_Declare(stb GIT_REPOSITORY https://github.com/nothings/stb.git GIT_TAG 21866938dc8288aec83f31bb02e655a0d3847cd7)
    # stb has no CMake project: made available, it is only downloaded
    FetchContent_MakeAvailable(astcenc stb)
    add_executable(hdpack_bake ${XBE_SDK_DIR}/tools/hdpack/main.cpp)
    target_compile_features(hdpack_bake PRIVATE cxx_std_20)
    target_compile_options(hdpack_bake PRIVATE -O2)
    target_include_directories(hdpack_bake PRIVATE ${stb_SOURCE_DIR})
    target_link_libraries(hdpack_bake PRIVATE astcenc-neon-static)
    set_target_properties(hdpack_bake PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${XBE_COMPILER_DIR})

    function(add_xbe_image target xbe config partitions game_dir)
    endfunction()
    return()
endif()

FetchContent_Declare(imgui GIT_REPOSITORY https://github.com/ocornut/imgui.git GIT_TAG v1.91.0 GIT_SHALLOW TRUE)
set(SDL_SHARED OFF CACHE BOOL "" FORCE)
set(SDL_STATIC ON CACHE BOOL "" FORCE)
set(SDL_TEST_LIBRARY OFF CACHE BOOL "" FORCE)
set(SDL_RENDER OFF CACHE BOOL "" FORCE)
set(SDL_GPU OFF CACHE BOOL "" FORCE)
set(SDL_CAMERA OFF CACHE BOOL "" FORCE)
set(SDL_ASSERTIONS release CACHE STRING "" FORCE)
# 3.4.22: iOS 27 made statusBarOrientation a no-op, and 3.4.16 sized a landscape window back to portrait from it
FetchContent_Declare(SDL3 GIT_REPOSITORY https://github.com/libsdl-org/SDL.git GIT_TAG release-3.4.22 GIT_SHALLOW TRUE)
FetchContent_Declare(vulkan_headers GIT_REPOSITORY https://github.com/KhronosGroup/Vulkan-Headers.git GIT_TAG v1.4.304
    GIT_SHALLOW TRUE)
# HLSL to SPIR-V in process: the library alone, no optimiser, tools or tests
set(ENABLE_HLSL ON CACHE BOOL "" FORCE)
set(ENABLE_OPT OFF CACHE BOOL "" FORCE)
set(GLSLANG_TESTS OFF CACHE BOOL "" FORCE)
set(GLSLANG_ENABLE_INSTALL OFF CACHE BOOL "" FORCE)
set(ENABLE_GLSLANG_BINARIES OFF CACHE BOOL "" FORCE)
set(BUILD_EXTERNAL OFF CACHE BOOL "" FORCE)
set(ENABLE_SPVREMAPPER OFF CACHE BOOL "" FORCE)
FetchContent_Declare(glslang GIT_REPOSITORY https://github.com/KhronosGroup/glslang.git GIT_TAG 16.6.0 GIT_SHALLOW TRUE)
FetchContent_Declare(stb GIT_REPOSITORY https://github.com/nothings/stb.git GIT_TAG 21866938dc8288aec83f31bb02e655a0d3847cd7)
# stb has no CMake project: made available, it is only downloaded
FetchContent_MakeAvailable(imgui SDL3 vulkan_headers glslang stb)

# files made by the scripts in scripts/apple
set(XBE_MOLTENVK_XCFRAMEWORK ${XBE_DEPS_DIR}/MoltenVK/MoltenVK/static/MoltenVK.xcframework CACHE PATH "static MoltenVK")
set(XBE_HD_PACK ${XBE_GAME_DIR}/out/hdpack/hd.pack CACHE FILEPATH "the baked HD texture pack")
set(XBE_HD_ALIASES ${XBE_GAME_DIR}/out/hdpack/aliases.txt CACHE FILEPATH "the HD texture pack's aliases")
set(XBE_LAUNCHER_MUSIC ${XBE_DEPS_DIR}/win/EnterTheMatrixRemastered/launcher/music.mp3 CACHE FILEPATH "the launcher's music")
set(XBE_FONT_BOLD $ENV{HOME}/Library/Fonts/BarlowSemiCondensed-SemiBold.ttf CACHE FILEPATH "the launcher's font")
set(XBE_FONT_MONO $ENV{HOME}/Library/Fonts/JetBrainsMono-Regular.ttf CACHE FILEPATH "the launcher's fixed width font")
set(XBE_BUNDLE_ID com.adamgoodapp.enterthematrix CACHE STRING "the iOS app's bundle identifier")
set(XBE_DEVELOPMENT_TEAM V7DQ232ZW4 CACHE STRING "the Apple developer team that signs the iOS app")
option(XBE_WITHOUT_HD_PACK "build without the HD texture pack (before scripts/apple/bake_hd_pack.sh ran)" OFF)

if(CMAKE_VERSION VERSION_LESS 3.28)
    message(FATAL_ERROR "The Apple build links MoltenVK.xcframework directly, which needs CMake 3.28 or later")
endif()
if(NOT EXISTS ${XBE_MOLTENVK_XCFRAMEWORK})
    message(FATAL_ERROR "${XBE_MOLTENVK_XCFRAMEWORK} is missing: run scripts/apple/fetch_deps.sh")
endif()
foreach(font ${XBE_FONT_BOLD} ${XBE_FONT_MONO})
    if(NOT EXISTS ${font})
        message(FATAL_ERROR "${font} is missing: brew install --cask font-barlow-semi-condensed font-jetbrains-mono")
    endif()
endforeach()
if(NOT XBE_WITHOUT_HD_PACK)
    foreach(file ${XBE_HD_PACK} ${XBE_HD_ALIASES})
        if(NOT EXISTS ${file})
            message(FATAL_ERROR "${file} is missing: run scripts/apple/bake_hd_pack.sh")
        endif()
    endforeach()
endif()

if(CMAKE_SYSTEM_NAME STREQUAL "iOS")
    set(XBE_IOS ON)
else()
    set(XBE_IOS OFF)
endif()

# Windows-only runtime files: the Apple build has its own in runtime/platform/apple
set(XBE_WINDOWS_ONLY gpu/d3d11.cpp gpu/d3d12.cpp gpu/framegen.cpp gpu/spirv.cpp audio/xaudio2.cpp app/main.cpp
    app/launcher_music.cpp app/game_code.cpp app/splash.cpp app/handover.cpp app/title_stats.cpp app/system_info.cpp)

function(add_xbe_image target xbe config partitions game_dir)
    set(GEN ${CMAKE_CURRENT_SOURCE_DIR}/generated/${game_dir})
    if(NOT EXISTS ${GEN}/x86_func_mapping.cpp)
        message(FATAL_ERROR "${GEN} holds no generated code: run scripts/apple/prepare_game.sh")
    endif()
    set(GEN_SOURCES ${GEN}/x86_func_mapping.cpp)
    math(EXPR last "${partitions} - 1")
    foreach(i RANGE ${last})
        list(APPEND GEN_SOURCES ${GEN}/x86_recomp.${i}.cpp)
    endforeach()

    # the recompiled code: objects of the executable itself, never an archive, so a host hook (a strong definition)
    # replaces the weak thunk of the same name
    add_library(${target}_code OBJECT ${GEN_SOURCES})
    target_include_directories(${target}_code PRIVATE ${XBE_SDK_DIR}/runtime ${GEN})
    target_compile_options(${target}_code PRIVATE -O2 -fno-strict-aliasing -ffp-contract=off -fexceptions -w)

    # the xbe's SHA-1: the app checks the game it finds is the release it was made from
    set(xbe_file ${CMAKE_CURRENT_SOURCE_DIR}/assets/${xbe})
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${xbe_file})
    file(SHA1 ${xbe_file} xbe_sha1)
    set(XBE_HASH ${CMAKE_CURRENT_BINARY_DIR}/${target}_xbe.cpp)
    file(CONFIGURE OUTPUT ${XBE_HASH} CONTENT "extern const char kImageSha1[] = \"${xbe_sha1}\";\n")

    file(GLOB runtime CONFIGURE_DEPENDS ${XBE_SDK_DIR}/runtime/*/*.cpp)
    foreach(f ${XBE_WINDOWS_ONLY})
        list(REMOVE_ITEM runtime ${XBE_SDK_DIR}/runtime/${f})
    endforeach()
    file(GLOB platform CONFIGURE_DEPENDS ${XBE_SDK_DIR}/runtime/platform/apple/*.cpp
        ${XBE_SDK_DIR}/runtime/platform/apple/*.mm)
    if(XBE_IOS)
        list(FILTER platform EXCLUDE REGEX "_macos\\.mm$")
    else()
        list(FILTER platform EXCLUDE REGEX "_ios\\.mm$")
    endif()
    file(GLOB game CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/src/${game_dir}/*.cpp)
    set(imgui ${imgui_SOURCE_DIR}/imgui.cpp ${imgui_SOURCE_DIR}/imgui_draw.cpp ${imgui_SOURCE_DIR}/imgui_tables.cpp
        ${imgui_SOURCE_DIR}/imgui_widgets.cpp ${imgui_SOURCE_DIR}/backends/imgui_impl_vulkan.cpp
        ${imgui_SOURCE_DIR}/backends/imgui_impl_metal.mm)
    if(NOT XBE_IOS)
        list(APPEND imgui ${imgui_SOURCE_DIR}/backends/imgui_impl_osx.mm)
    endif()

    # files the app reads from its bundle
    set(resources ${XBE_FONT_BOLD} ${XBE_FONT_MONO})
    if(NOT XBE_WITHOUT_HD_PACK)
        list(APPEND resources ${XBE_HD_PACK} ${XBE_HD_ALIASES})
    endif()
    if(EXISTS ${XBE_LAUNCHER_MUSIC})
        list(APPEND resources ${XBE_LAUNCHER_MUSIC})
    endif()
    set(apple ${CMAKE_CURRENT_SOURCE_DIR}/apple)
    if(XBE_IOS)
        list(APPEND resources ${apple}/Assets.xcassets ${apple}/LaunchScreen.storyboard)
    endif()

    add_executable(${target} MACOSX_BUNDLE ${runtime} ${platform} ${XBE_HOST_SOURCES} ${game} ${imgui} ${XBE_HASH}
        $<TARGET_OBJECTS:${target}_code> ${resources})
    set_source_files_properties(${resources} PROPERTIES MACOSX_PACKAGE_LOCATION Resources)
    if(XBE_IOS)
        set_target_properties(${target} PROPERTIES RESOURCE "${resources}")
    else()
        # the icon: the asset catalog compiled into the bundle's Resources
        set(icon_dir ${CMAKE_CURRENT_BINARY_DIR}/${target}_assets)
        add_custom_command(OUTPUT ${icon_dir}/Assets.car ${icon_dir}/AppIcon.icns
            COMMAND ${CMAKE_COMMAND} -E make_directory ${icon_dir}
            COMMAND xcrun actool --compile ${icon_dir} --platform macosx --minimum-deployment-target 14.0
                    --app-icon AppIcon --output-partial-info-plist ${icon_dir}/partial.plist ${apple}/Assets.xcassets
            DEPENDS ${apple}/Assets.xcassets/AppIcon.appiconset/Contents.json
                    ${apple}/Assets.xcassets/AppIcon.appiconset/icon_1024.png
            COMMENT "Compiling the asset catalog"
            VERBATIM)
        target_sources(${target} PRIVATE ${icon_dir}/Assets.car ${icon_dir}/AppIcon.icns)
        set_source_files_properties(${icon_dir}/Assets.car ${icon_dir}/AppIcon.icns PROPERTIES
            MACOSX_PACKAGE_LOCATION Resources GENERATED TRUE)
    endif()

    target_include_directories(${target} BEFORE PRIVATE ${XBE_SDK_DIR}/runtime/platform/compat)
    target_include_directories(${target} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src ${XBE_SDK_DIR}/runtime ${GEN})
    target_include_directories(${target} SYSTEM PRIVATE ${imgui_SOURCE_DIR} ${imgui_SOURCE_DIR}/backends ${stb_SOURCE_DIR}
        ${glslang_SOURCE_DIR})
    target_compile_definitions(${target} PRIVATE XBE_APPLE=1 IMGUI_IMPL_VULKAN_NO_PROTOTYPES VK_USE_PLATFORM_METAL_EXT
        IMGUI_USER_CONFIG="platform/imconfig_xbe.h" IMGUI_IMPL_METAL_CPP_EXTENSIONS=0)
    if(XBE_IOS)
        target_compile_definitions(${target} PRIVATE XBE_IOS=1)
    endif()
    target_compile_options(${target} PRIVATE -fno-strict-aliasing -ffp-contract=off
        $<$<COMPILE_LANGUAGE:OBJCXX>:-fobjc-arc> $<$<COMPILE_LANGUAGE:OBJC>:-fobjc-arc>)

    target_link_libraries(${target} PRIVATE SDL3::SDL3-static glslang::glslang glslang::glslang-default-resource-limits
        glslang::SPIRV tomlplusplus::tomlplusplus Vulkan::Headers ${XBE_MOLTENVK_XCFRAMEWORK}
        "-framework Metal" "-framework MetalKit" "-framework QuartzCore" "-framework CoreGraphics" "-framework CoreFoundation"
        "-framework Foundation" "-framework IOSurface" "-framework GameController" "-framework CoreHaptics"
        "-framework AVFoundation" "-framework AudioToolbox" "-framework CoreAudio" "-framework Security"
        "-framework UniformTypeIdentifiers")
    if(XBE_IOS)
        target_link_libraries(${target} PRIVATE "-framework UIKit")
        set(plist ${apple}/Info-iOS.plist)
    else()
        target_link_libraries(${target} PRIVATE "-framework AppKit" "-framework IOKit")
        set(plist ${apple}/Info-macOS.plist)
    endif()

    set_target_properties(${target} PROPERTIES
        OUTPUT_NAME EnterTheMatrix
        MACOSX_BUNDLE_INFO_PLIST ${plist}
        XCODE_ATTRIBUTE_PRODUCT_BUNDLE_IDENTIFIER ${XBE_BUNDLE_ID}
        XCODE_ATTRIBUTE_DEVELOPMENT_TEAM ${XBE_DEVELOPMENT_TEAM}
        XCODE_ATTRIBUTE_CODE_SIGN_STYLE Automatic
        XCODE_ATTRIBUTE_TARGETED_DEVICE_FAMILY "1,2"
        XCODE_ATTRIBUTE_ASSETCATALOG_COMPILER_APPICON_NAME AppIcon
        XCODE_ATTRIBUTE_CLANG_ENABLE_OBJC_ARC YES  # the Xcode generator drops the language-specific -fobjc-arc above
        XCODE_ATTRIBUTE_ENABLE_BITCODE NO)
    if(XBE_IOS)
        set_target_properties(${target} PROPERTIES
            XCODE_ATTRIBUTE_CODE_SIGN_ENTITLEMENTS ${apple}/EnterTheMatrix-iOS.entitlements
            # an archive holds the app only when it is installed into Applications
            XCODE_ATTRIBUTE_SKIP_INSTALL NO
            XCODE_ATTRIBUTE_INSTALL_PATH "$(LOCAL_APPS_DIR)")
    endif()
endfunction()
