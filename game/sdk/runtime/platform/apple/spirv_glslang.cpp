// gpu/spirv.h on Apple: HLSL to SPIR-V in process with glslang's HLSL front end (no DXC on iOS)
#include "gpu/spirv.h"

#include <glslang/Public/ResourceLimits.h>
#include <glslang/Public/ShaderLang.h>
#include <SPIRV/GlslangToSpv.h>

#include <cstring>
#include <mutex>
#include <vector>

namespace gpu {

Microsoft::WRL::ComPtr<ID3DBlob> CompileSpirv(const std::string& src, const std::string& entry,
                                              const std::string& profile, std::string& errors) {
    static std::once_flag init;
    std::call_once(init, [] { glslang::InitializeProcess(); });
    static std::mutex lock;  // the renderer and frame generation may compile at once
    std::lock_guard guard(lock);

    EShLanguage stage;
    if (profile.rfind("vs", 0) == 0) {
        stage = EShLangVertex;
    } else if (profile.rfind("ps", 0) == 0) {
        stage = EShLangFragment;
    } else {
        errors = "glslang: profile " + profile + " is not compiled on this platform";
        return {};
    }
    glslang::TShader shader(stage);
    const char* text = src.c_str();
    const int length = int(src.size());
    shader.setStringsWithLengths(&text, &length, 1);
    shader.setEnvInput(glslang::EShSourceHlsl, stage, glslang::EShClientVulkan, 100);
    shader.setEnvClient(glslang::EShClientVulkan, glslang::EShTargetVulkan_1_1);
    shader.setEnvTarget(glslang::EShTargetSpv, glslang::EShTargetSpv_1_3);
    shader.setEntryPoint("main");
    shader.setSourceEntryPoint(entry.c_str());
    shader.setShiftBinding(glslang::EResTexture, kSpirvTextureBinding);
    shader.setShiftBinding(glslang::EResSampler, kSpirvSamplerBinding);
    shader.setDxPositionW(true);
    shader.setAutoMapLocations(true);
    const EShMessages messages = EShMessages(EShMsgSpvRules | EShMsgVulkanRules | EShMsgReadHlsl);
    if (!shader.parse(GetDefaultResources(), 100, false, messages)) {
        errors = std::string(shader.getInfoLog()) + shader.getInfoDebugLog();
        return {};
    }
    glslang::TProgram program;
    program.addShader(&shader);
    // the register shifts and locations are applied here
    if (!program.link(messages) || !program.mapIO()) {
        errors = std::string(program.getInfoLog()) + program.getInfoDebugLog();
        return {};
    }
    std::vector<unsigned int> words;
    glslang::SpvOptions options;
    options.disableOptimizer = true;
    glslang::GlslangToSpv(*program.getIntermediate(stage), words, &options);
    Microsoft::WRL::ComPtr<ID3DBlob> blob;
    if (words.empty() || FAILED(D3DCreateBlob(words.size() * sizeof(unsigned int), &blob))) {
        errors = "glslang: no SPIR-V";
        return {};
    }
    std::memcpy(blob->GetBufferPointer(), words.data(), words.size() * sizeof(unsigned int));
    return blob;
}

}  // namespace gpu
