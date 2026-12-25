#include <webgpu/webgpu.h>
#include "API/GraphicsApiSelection.h"
#include "API/ImageView.h"
#include "API/RHI.h"
#include "RenderPass.h"
#include "Texture.h"
#include "ExternalTexture.h"
#include "Common/RunOptions.h"
#if defined(PE_WIN32)
#include "API/DX12/Dx12ImageViewImpl.h"
#include <Windows.h>
#endif

// clang-format off
static const uint32_t kDoubleShaderSpirv[] = {
    0x07230203, 0x00010000, 0x0008000b, 0x00000025, 0x00000000, 0x00020011, 0x00000001, 0x0006000b,
    0x00000001, 0x4c534c47, 0x6474732e, 0x3035342e, 0x00000000, 0x0003000e, 0x00000000, 0x00000001,
    0x0006000f, 0x00000005, 0x00000004, 0x6e69616d, 0x00000000, 0x0000000b, 0x00060010, 0x00000004,
    0x00000011, 0x00000040, 0x00000001, 0x00000001, 0x00030003, 0x00000002, 0x000001c2, 0x00040005,
    0x00000004, 0x6e69616d, 0x00000000, 0x00030005, 0x00000008, 0x00786469, 0x00080005, 0x0000000b,
    0x475f6c67, 0x61626f6c, 0x766e496c, 0x7461636f, 0x496e6f69, 0x00000044, 0x00040005, 0x00000011,
    0x4274754f, 0x00006675, 0x00050006, 0x00000011, 0x00000000, 0x61746164, 0x00000000, 0x00040005,
    0x00000013, 0x4274756f, 0x00006675, 0x00040005, 0x00000018, 0x75426e49, 0x00000066, 0x00050006,
    0x00000018, 0x00000000, 0x61746164, 0x00000000, 0x00040005, 0x0000001a, 0x75426e69, 0x00000066,
    0x00040047, 0x0000000b, 0x0000000b, 0x0000001c, 0x00040047, 0x00000010, 0x00000006, 0x00000004,
    0x00030047, 0x00000011, 0x00000003, 0x00050048, 0x00000011, 0x00000000, 0x00000023, 0x00000000,
    0x00040047, 0x00000013, 0x00000021, 0x00000001, 0x00040047, 0x00000013, 0x00000022, 0x00000000,
    0x00040047, 0x00000017, 0x00000006, 0x00000004, 0x00030047, 0x00000018, 0x00000003, 0x00050048,
    0x00000018, 0x00000000, 0x00000023, 0x00000000, 0x00040047, 0x0000001a, 0x00000021, 0x00000000,
    0x00040047, 0x0000001a, 0x00000022, 0x00000000, 0x00040047, 0x00000024, 0x0000000b, 0x00000019,
    0x00020013, 0x00000002, 0x00030021, 0x00000003, 0x00000002, 0x00040015, 0x00000006, 0x00000020,
    0x00000000, 0x00040020, 0x00000007, 0x00000007, 0x00000006, 0x00040017, 0x00000009, 0x00000006,
    0x00000003, 0x00040020, 0x0000000a, 0x00000001, 0x00000009, 0x0004003b, 0x0000000a, 0x0000000b,
    0x00000001, 0x0004002b, 0x00000006, 0x0000000c, 0x00000000, 0x00040020, 0x0000000d, 0x00000001,
    0x00000006, 0x0003001d, 0x00000010, 0x00000006, 0x0003001e, 0x00000011, 0x00000010, 0x00040020,
    0x00000012, 0x00000002, 0x00000011, 0x0004003b, 0x00000012, 0x00000013, 0x00000002, 0x00040015,
    0x00000014, 0x00000020, 0x00000001, 0x0004002b, 0x00000014, 0x00000015, 0x00000000, 0x0003001d,
    0x00000017, 0x00000006, 0x0003001e, 0x00000018, 0x00000017, 0x00040020, 0x00000019, 0x00000002,
    0x00000018, 0x0004003b, 0x00000019, 0x0000001a, 0x00000002, 0x00040020, 0x0000001c, 0x00000002,
    0x00000006, 0x0004002b, 0x00000006, 0x0000001f, 0x00000002, 0x0004002b, 0x00000006, 0x00000022,
    0x00000040, 0x0004002b, 0x00000006, 0x00000023, 0x00000001, 0x0006002c, 0x00000009, 0x00000024,
    0x00000022, 0x00000023, 0x00000023, 0x00050036, 0x00000002, 0x00000004, 0x00000000, 0x00000003,
    0x000200f8, 0x00000005, 0x0004003b, 0x00000007, 0x00000008, 0x00000007, 0x00050041, 0x0000000d,
    0x0000000e, 0x0000000b, 0x0000000c, 0x0004003d, 0x00000006, 0x0000000f, 0x0000000e, 0x0003003e,
    0x00000008, 0x0000000f, 0x0004003d, 0x00000006, 0x00000016, 0x00000008, 0x0004003d, 0x00000006,
    0x0000001b, 0x00000008, 0x00060041, 0x0000001c, 0x0000001d, 0x0000001a, 0x00000015, 0x0000001b,
    0x0004003d, 0x00000006, 0x0000001e, 0x0000001d, 0x00050084, 0x00000006, 0x00000020, 0x0000001e,
    0x0000001f, 0x00060041, 0x0000001c, 0x00000021, 0x00000013, 0x00000015, 0x00000016, 0x0003003e,
    0x00000021, 0x00000020, 0x000100fd, 0x00010038,
};
// clang-format on
static const size_t kDoubleShaderSpirvSize = sizeof(kDoubleShaderSpirv) / sizeof(uint32_t);

static int g_errors = 0;

#define CHECK(cond, msg)                                \
    do                                                  \
    {                                                   \
        if (!(cond))                                    \
        {                                               \
            fprintf(stderr, "FAIL: %s  (%s:%d)\n", msg, \
                    __FILE__, __LINE__);                \
            g_errors++;                                 \
        }                                               \
        else                                            \
        {                                               \
            printf("  OK: %s\n", msg);                  \
        }                                               \
    }                                                   \
    while (0)

static void uncapturedError(WGPUDevice const *device, WGPUErrorType type,
                            WGPUStringView message, void *userdata1, void *userdata2)
{
    (void)device;
    (void)userdata1;
    (void)userdata2;
    fprintf(stderr, "[WebGPU uncaptured error type=%d] %.*s\n",
            static_cast<int>(type),
            message.data ? static_cast<int>(message.length) : 0,
            message.data ? message.data : "");
    g_errors++;
}

static const char *BackendName(WGPUBackendType backend)
{
    switch (backend)
    {
    case WGPUBackendType_D3D12:
        return "D3D12";
    case WGPUBackendType_Vulkan:
        return "Vulkan";
    default:
        return "Unknown";
    }
}

static WGPUStringView sv(const char *text)
{
    return WGPUStringView{text, WGPU_STRLEN};
}

static WGPUShaderModule CreateWgslShader(WGPUDevice device, const char *label, const char *wgsl)
{
    WGPUShaderSourceWGSL source{};
    source.chain.sType = WGPUSType_ShaderSourceWGSL;
    source.code = sv(wgsl);

    WGPUShaderModuleDescriptor desc{};
    desc.label = sv(label);
    desc.nextInChain = &source.chain;

    return wgpuDeviceCreateShaderModule(device, &desc);
}

static bool ReadbackBuffer(WGPUInstance instance, WGPUBuffer buffer, void *dst, size_t size)
{
    bool mapDone = false;
    WGPUBufferMapCallbackInfo mapCb{};
    mapCb.mode = WGPUCallbackMode_AllowProcessEvents;
    mapCb.callback = [](WGPUMapAsyncStatus status, WGPUStringView msg, void *u1, void *u2)
    {
        (void)msg;
        (void)u2;
        *static_cast<bool *>(u1) = (status == WGPUMapAsyncStatus_Success);
    };
    mapCb.userdata1 = &mapDone;

    WGPUFuture mapFuture = wgpuBufferMapAsync(buffer, WGPUMapMode_Read, 0, size, mapCb);
    WGPUFutureWaitInfo waitInfo{mapFuture, WGPU_FALSE};
    wgpuInstanceWaitAny(instance, 1, &waitInfo, UINT64_MAX);

    bool ok = false;
    if (mapDone)
    {
        const void *data = wgpuBufferGetConstMappedRange(buffer, 0, size);
        if (data)
        {
            std::memcpy(dst, data, size);
            ok = true;
        }

        wgpuBufferUnmap(buffer);
    }

    return ok;
}

static void RunCApiAndProcsTest(WGPUInstance instance, WGPUAdapter adapter, WGPUDevice device)
{
    printf("\n--- 16. C API, ReturnedWithOwnership & Procs ---\n");

    CHECK(wgpuGetProcAddress(sv("wgpuRenderPassEncoderSetImmediates")) != nullptr,
          "wgpuGetProcAddress resolves wgpuRenderPassEncoderSetImmediates");
    CHECK(wgpuGetProcAddress(sv("wgpuRenderPassEncoderSetBlendConstant")) != nullptr,
          "wgpuGetProcAddress resolves wgpuRenderPassEncoderSetBlendConstant");

    WGPUSupportedFeatures adapterFeatures{};
    wgpuAdapterGetFeatures(adapter, &adapterFeatures);
    CHECK(adapterFeatures.featureCount == 0 || adapterFeatures.features != nullptr,
          "wgpuAdapterGetFeatures returns valid list");
    wgpuSupportedFeaturesFreeMembers(adapterFeatures);

    WGPUSupportedFeatures deviceFeatures{};
    wgpuDeviceGetFeatures(device, &deviceFeatures);
    CHECK(deviceFeatures.featureCount == 0 || deviceFeatures.features != nullptr,
          "wgpuDeviceGetFeatures returns valid list");
    wgpuSupportedFeaturesFreeMembers(deviceFeatures);

    WGPUAdapterInfo deviceAdapterInfo{};
    const WGPUStatus infoStatus = wgpuDeviceGetAdapterInfo(device, &deviceAdapterInfo);
    CHECK(infoStatus == WGPUStatus_Success, "wgpuDeviceGetAdapterInfo succeeds");
    CHECK(deviceAdapterInfo.device.length > 0 && deviceAdapterInfo.device.data != nullptr,
          "wgpuDeviceGetAdapterInfo populates device name");
    wgpuAdapterInfoFreeMembers(deviceAdapterInfo);

    CHECK(wgpuInstanceHasWGSLLanguageFeature(
              instance, WGPUWGSLLanguageFeatureName_ImmediateAddressSpace) == WGPU_TRUE,
          "instance supports WGSL immediate_address_space");

    WGPUSupportedWGSLLanguageFeatures wgslFeatures{};
    wgpuInstanceGetWGSLLanguageFeatures(instance, &wgslFeatures);
    bool listedImmediate = false;
    for (size_t i = 0; i < wgslFeatures.featureCount; ++i)
    {
        if (wgslFeatures.features[i] == WGPUWGSLLanguageFeatureName_ImmediateAddressSpace)
            listedImmediate = true;
    }
    CHECK(wgslFeatures.featureCount > 0 && wgslFeatures.features != nullptr,
          "wgpuInstanceGetWGSLLanguageFeatures returns non-empty list");
    CHECK(listedImmediate, "WGSL language features include ImmediateAddressSpace");
    wgpuSupportedWGSLLanguageFeaturesFreeMembers(wgslFeatures);

    WGPULimits adapterLimits{};
    const WGPUStatus limitsStatus = wgpuAdapterGetLimits(adapter, &adapterLimits);
    CHECK(limitsStatus == WGPUStatus_Success, "wgpuAdapterGetLimits succeeds");
    CHECK(adapterLimits.maxImmediateSize >= 64, "adapter maxImmediateSize >= 64");
}

static void RunImmediatesComputeTest(WGPUInstance instance, WGPUDevice device, WGPUQueue queue)
{
    printf("\n--- 17. Immediate Data Compute Round-Trip ---\n");

    const char *wgsl = R"(
requires immediate_address_space;
struct Imm { a: u32, b: u32, c: u32, d: u32 };
var<immediate> imm: Imm;
@group(0) @binding(0) var<storage, read_write> outBuf: array<u32, 4>;
@compute @workgroup_size(1) fn main() {
    outBuf[0] = imm.a;
    outBuf[1] = imm.b;
    outBuf[2] = imm.c;
    outBuf[3] = imm.d;
}
)";

    const uint32_t expected[4] = {0x11223344u, 0x55667788u, 42u, 99u};
    const uint64_t bufSize = sizeof(expected);

    WGPUBufferDescriptor outDesc{};
    outDesc.label = sv("imm_output");
    outDesc.size = bufSize;
    outDesc.usage = WGPUBufferUsage_Storage | WGPUBufferUsage_CopySrc;
    WGPUBuffer outBuf = wgpuDeviceCreateBuffer(device, &outDesc);
    CHECK(outBuf != nullptr, "immediate output buffer created");

    WGPUBufferDescriptor readDesc{};
    readDesc.label = sv("imm_readback");
    readDesc.size = bufSize;
    readDesc.usage = WGPUBufferUsage_MapRead | WGPUBufferUsage_CopyDst;
    WGPUBuffer readBuf = wgpuDeviceCreateBuffer(device, &readDesc);
    CHECK(readBuf != nullptr, "immediate readback buffer created");

    WGPUShaderModule shader = CreateWgslShader(device, "imm_compute_shader", wgsl);
    CHECK(shader != nullptr, "immediate compute shader created");

    WGPUBindGroupLayoutEntry bglEntry{};
    bglEntry.binding = 0;
    bglEntry.visibility = WGPUShaderStage_Compute;
    bglEntry.buffer.type = WGPUBufferBindingType_Storage;
    bglEntry.buffer.minBindingSize = bufSize;

    WGPUBindGroupLayoutDescriptor bglDesc{};
    bglDesc.label = sv("imm_bgl");
    bglDesc.entryCount = 1;
    bglDesc.entries = &bglEntry;
    WGPUBindGroupLayout bgl = wgpuDeviceCreateBindGroupLayout(device, &bglDesc);
    CHECK(bgl != nullptr, "immediate bind group layout created");

    WGPUPipelineLayoutDescriptor plDesc{};
    plDesc.label = sv("imm_pl");
    plDesc.bindGroupLayoutCount = 1;
    plDesc.bindGroupLayouts = &bgl;
    plDesc.immediateSize = static_cast<uint32_t>(bufSize);
    WGPUPipelineLayout pl = bgl ? wgpuDeviceCreatePipelineLayout(device, &plDesc) : nullptr;
    CHECK(pl != nullptr, "immediate pipeline layout created");

    WGPUComputePipelineDescriptor cpDesc{};
    cpDesc.label = sv("imm_pipeline");
    cpDesc.layout = pl;
    cpDesc.compute.module = shader;
    cpDesc.compute.entryPoint = sv("main");
    WGPUComputePipeline pipeline = (shader && pl) ? wgpuDeviceCreateComputePipeline(device, &cpDesc) : nullptr;
    CHECK(pipeline != nullptr, "immediate compute pipeline created");

    WGPUBindGroupEntry bgEntry{};
    bgEntry.binding = 0;
    bgEntry.buffer = outBuf;
    bgEntry.offset = 0;
    bgEntry.size = bufSize;

    WGPUBindGroupDescriptor bgDesc{};
    bgDesc.label = sv("imm_bg");
    bgDesc.layout = bgl;
    bgDesc.entryCount = 1;
    bgDesc.entries = &bgEntry;
    WGPUBindGroup bg = (bgl && outBuf) ? wgpuDeviceCreateBindGroup(device, &bgDesc) : nullptr;
    CHECK(bg != nullptr, "immediate bind group created");

    if (pipeline && bg && outBuf && readBuf)
    {
        WGPUCommandEncoderDescriptor ceDesc{};
        ceDesc.label = sv("imm_encoder");
        WGPUCommandEncoder encoder = wgpuDeviceCreateCommandEncoder(device, &ceDesc);

        WGPUComputePassDescriptor passDesc{};
        passDesc.label = sv("imm_pass");
        WGPUComputePassEncoder pass =
            encoder ? wgpuCommandEncoderBeginComputePass(encoder, &passDesc) : nullptr;

        if (pass)
        {
            wgpuComputePassEncoderSetPipeline(pass, pipeline);
            wgpuComputePassEncoderSetBindGroup(pass, 0, bg, 0, nullptr);
            wgpuComputePassEncoderSetImmediates(pass, 0, expected, sizeof(expected));
            wgpuComputePassEncoderDispatchWorkgroups(pass, 1, 1, 1);
            wgpuComputePassEncoderEnd(pass);
        }

        if (encoder)
            wgpuCommandEncoderCopyBufferToBuffer(encoder, outBuf, 0, readBuf, 0, bufSize);

        WGPUCommandBufferDescriptor cbDesc{};
        cbDesc.label = sv("imm_cmd");
        WGPUCommandBuffer cmdBuf = encoder ? wgpuCommandEncoderFinish(encoder, &cbDesc) : nullptr;
        CHECK(cmdBuf != nullptr, "immediate command buffer finished");

        if (cmdBuf)
        {
            wgpuQueueSubmit(queue, 1, &cmdBuf);

            uint32_t actual[4] = {};
            const bool mapped = ReadbackBuffer(instance, readBuf, actual, sizeof(actual));
            CHECK(mapped, "immediate readback succeeded");

            const bool matched = mapped &&
                                 actual[0] == expected[0] &&
                                 actual[1] == expected[1] &&
                                 actual[2] == expected[2] &&
                                 actual[3] == expected[3];
            if (mapped && !matched)
            {
                fprintf(stderr,
                        "  IMM MISMATCH: got {0x%08X, 0x%08X, %u, %u}, expected {0x%08X, 0x%08X, %u, %u}\n",
                        actual[0], actual[1], actual[2], actual[3],
                        expected[0], expected[1], expected[2], expected[3]);
            }
            CHECK(matched, "immediate data round-trip matches all 4 u32 values");
            wgpuCommandBufferRelease(cmdBuf);
        }

        if (pass)
            wgpuComputePassEncoderRelease(pass);
        if (encoder)
            wgpuCommandEncoderRelease(encoder);
    }

    if (bg)
        wgpuBindGroupRelease(bg);
    if (pipeline)
        wgpuComputePipelineRelease(pipeline);
    if (pl)
        wgpuPipelineLayoutRelease(pl);
    if (bgl)
        wgpuBindGroupLayoutRelease(bgl);
    if (shader)
        wgpuShaderModuleRelease(shader);
    if (readBuf)
        wgpuBufferRelease(readBuf);
    if (outBuf)
        wgpuBufferRelease(outBuf);
}

static void RunDispatchIndirectComputeTest(WGPUInstance instance, WGPUDevice device, WGPUQueue queue)
{
    printf("\n--- 18. DispatchWorkgroupsIndirect Compute Round-Trip ---\n");

    const char *wgsl = R"(
@group(0) @binding(0) var<storage, read_write> outBuf: array<u32, 4>;
@compute @workgroup_size(1) fn main(@builtin(global_invocation_id) id: vec3u) {
    outBuf[id.x] = id.x + 100u;
}
)";

    const uint32_t indirectArgs[3] = {4u, 1u, 1u};
    const uint64_t outSize = 4 * sizeof(uint32_t);

    WGPUBufferDescriptor indirectDesc{};
    indirectDesc.label = sv("indirect_args");
    indirectDesc.size = sizeof(indirectArgs);
    indirectDesc.usage = WGPUBufferUsage_Indirect | WGPUBufferUsage_CopyDst;
    WGPUBuffer indirectBuf = wgpuDeviceCreateBuffer(device, &indirectDesc);
    CHECK(indirectBuf != nullptr, "indirect dispatch buffer created");

    if (indirectBuf)
        wgpuQueueWriteBuffer(queue, indirectBuf, 0, indirectArgs, sizeof(indirectArgs));

    WGPUBufferDescriptor outDesc{};
    outDesc.label = sv("indirect_output");
    outDesc.size = outSize;
    outDesc.usage = WGPUBufferUsage_Storage | WGPUBufferUsage_CopySrc;
    WGPUBuffer outBuf = wgpuDeviceCreateBuffer(device, &outDesc);
    CHECK(outBuf != nullptr, "indirect output buffer created");

    WGPUBufferDescriptor readDesc{};
    readDesc.label = sv("indirect_readback");
    readDesc.size = outSize;
    readDesc.usage = WGPUBufferUsage_MapRead | WGPUBufferUsage_CopyDst;
    WGPUBuffer readBuf = wgpuDeviceCreateBuffer(device, &readDesc);
    CHECK(readBuf != nullptr, "indirect readback buffer created");

    WGPUShaderModule shader = CreateWgslShader(device, "indirect_compute_shader", wgsl);
    CHECK(shader != nullptr, "indirect compute shader created");

    WGPUBindGroupLayoutEntry bglEntry{};
    bglEntry.binding = 0;
    bglEntry.visibility = WGPUShaderStage_Compute;
    bglEntry.buffer.type = WGPUBufferBindingType_Storage;
    bglEntry.buffer.minBindingSize = outSize;

    WGPUBindGroupLayoutDescriptor bglDesc{};
    bglDesc.label = sv("indirect_bgl");
    bglDesc.entryCount = 1;
    bglDesc.entries = &bglEntry;
    WGPUBindGroupLayout bgl = wgpuDeviceCreateBindGroupLayout(device, &bglDesc);

    WGPUPipelineLayoutDescriptor plDesc{};
    plDesc.label = sv("indirect_pl");
    plDesc.bindGroupLayoutCount = 1;
    plDesc.bindGroupLayouts = &bgl;
    WGPUPipelineLayout pl = bgl ? wgpuDeviceCreatePipelineLayout(device, &plDesc) : nullptr;

    WGPUComputePipelineDescriptor cpDesc{};
    cpDesc.label = sv("indirect_pipeline");
    cpDesc.layout = pl;
    cpDesc.compute.module = shader;
    cpDesc.compute.entryPoint = sv("main");
    WGPUComputePipeline pipeline = (shader && pl) ? wgpuDeviceCreateComputePipeline(device, &cpDesc) : nullptr;
    CHECK(pipeline != nullptr, "indirect compute pipeline created");

    WGPUBindGroupEntry bgEntry{};
    bgEntry.binding = 0;
    bgEntry.buffer = outBuf;
    bgEntry.offset = 0;
    bgEntry.size = outSize;

    WGPUBindGroupDescriptor bgDesc{};
    bgDesc.label = sv("indirect_bg");
    bgDesc.layout = bgl;
    bgDesc.entryCount = 1;
    bgDesc.entries = &bgEntry;
    WGPUBindGroup bg = (bgl && outBuf) ? wgpuDeviceCreateBindGroup(device, &bgDesc) : nullptr;

    if (pipeline && bg && indirectBuf && outBuf && readBuf)
    {
        WGPUCommandEncoderDescriptor ceDesc{};
        ceDesc.label = sv("indirect_encoder");
        WGPUCommandEncoder encoder = wgpuDeviceCreateCommandEncoder(device, &ceDesc);

        WGPUComputePassDescriptor passDesc{};
        passDesc.label = sv("indirect_pass");
        WGPUComputePassEncoder pass =
            encoder ? wgpuCommandEncoderBeginComputePass(encoder, &passDesc) : nullptr;

        if (pass)
        {
            wgpuComputePassEncoderSetPipeline(pass, pipeline);
            wgpuComputePassEncoderSetBindGroup(pass, 0, bg, 0, nullptr);
            wgpuComputePassEncoderDispatchWorkgroupsIndirect(pass, indirectBuf, 0);
            wgpuComputePassEncoderEnd(pass);
        }

        if (encoder)
            wgpuCommandEncoderCopyBufferToBuffer(encoder, outBuf, 0, readBuf, 0, outSize);

        WGPUCommandBufferDescriptor cbDesc{};
        cbDesc.label = sv("indirect_cmd");
        WGPUCommandBuffer cmdBuf = encoder ? wgpuCommandEncoderFinish(encoder, &cbDesc) : nullptr;
        CHECK(cmdBuf != nullptr, "indirect dispatch command buffer finished");

        if (cmdBuf)
        {
            wgpuQueueSubmit(queue, 1, &cmdBuf);

            uint32_t actual[4] = {};
            const bool mapped = ReadbackBuffer(instance, readBuf, actual, sizeof(actual));
            CHECK(mapped, "indirect dispatch readback succeeded");

            const bool matched = mapped &&
                                 actual[0] == 100u &&
                                 actual[1] == 101u &&
                                 actual[2] == 102u &&
                                 actual[3] == 103u;
            if (mapped && !matched)
            {
                fprintf(stderr,
                        "  INDIRECT MISMATCH: got {%u, %u, %u, %u}, expected {100, 101, 102, 103}\n",
                        actual[0], actual[1], actual[2], actual[3]);
            }
            CHECK(matched, "dispatchWorkgroupsIndirect produces {100, 101, 102, 103}");
            wgpuCommandBufferRelease(cmdBuf);
        }

        if (pass)
            wgpuComputePassEncoderRelease(pass);
        if (encoder)
            wgpuCommandEncoderRelease(encoder);
    }

    if (bg)
        wgpuBindGroupRelease(bg);
    if (pipeline)
        wgpuComputePipelineRelease(pipeline);
    if (pl)
        wgpuPipelineLayoutRelease(pl);
    if (bgl)
        wgpuBindGroupLayoutRelease(bgl);
    if (shader)
        wgpuShaderModuleRelease(shader);
    if (readBuf)
        wgpuBufferRelease(readBuf);
    if (outBuf)
        wgpuBufferRelease(outBuf);
    if (indirectBuf)
        wgpuBufferRelease(indirectBuf);
}

static void RunTextureCopyRoundTripTest(WGPUInstance instance, WGPUDevice device, WGPUQueue queue)
{
    printf("\n--- 19. Encoder Texture Copy Round-Trip ---\n");

    constexpr uint32_t kMip1Dim = 4;
    constexpr uint32_t kBytesPerRow = 256;
    constexpr uint64_t kStagingSize = kBytesPerRow * kMip1Dim;

    WGPUTextureDescriptor texDesc{};
    texDesc.usage = WGPUTextureUsage_CopySrc | WGPUTextureUsage_CopyDst;
    texDesc.dimension = WGPUTextureDimension_2D;
    texDesc.size = {8, 8, 1};
    texDesc.format = WGPUTextureFormat_RGBA8Unorm;
    texDesc.mipLevelCount = 2;
    texDesc.sampleCount = 1;

    texDesc.label = sv("copy_src_tex");
    WGPUTexture srcTex = wgpuDeviceCreateTexture(device, &texDesc);
    CHECK(srcTex != nullptr, "copy source texture created");

    texDesc.label = sv("copy_dst_tex");
    WGPUTexture dstTex = wgpuDeviceCreateTexture(device, &texDesc);
    CHECK(dstTex != nullptr, "copy destination texture created");

    auto patternByte = [](uint32_t x, uint32_t y, uint32_t channel) -> uint8_t
    {
        switch (channel)
        {
        case 0:
            return static_cast<uint8_t>(16u + x * 32u + y * 8u);
        case 1:
            return static_cast<uint8_t>(40u + y * 48u);
        case 2:
            return static_cast<uint8_t>(100u + x * 25u);
        default:
            return static_cast<uint8_t>(200u + y * 10u + x);
        }
    };

    WGPUBufferDescriptor uploadDesc{};
    uploadDesc.label = sv("copy_upload_buf");
    uploadDesc.size = kStagingSize;
    uploadDesc.usage = WGPUBufferUsage_CopySrc;
    uploadDesc.mappedAtCreation = WGPU_TRUE;
    WGPUBuffer uploadBuf = wgpuDeviceCreateBuffer(device, &uploadDesc);
    CHECK(uploadBuf != nullptr, "texture copy upload buffer created");

    if (uploadBuf)
    {
        auto *dst = static_cast<uint8_t *>(wgpuBufferGetMappedRange(uploadBuf, 0, kStagingSize));
        if (dst)
        {
            std::memset(dst, 0, kStagingSize);
            for (uint32_t y = 0; y < kMip1Dim; ++y)
            {
                for (uint32_t x = 0; x < kMip1Dim; ++x)
                {
                    uint8_t *px = dst + y * kBytesPerRow + x * 4;
                    for (uint32_t c = 0; c < 4; ++c)
                        px[c] = patternByte(x, y, c);
                }
            }
        }

        wgpuBufferUnmap(uploadBuf);
    }

    WGPUBufferDescriptor readDesc{};
    readDesc.label = sv("copy_readback_buf");
    readDesc.size = kStagingSize;
    readDesc.usage = WGPUBufferUsage_MapRead | WGPUBufferUsage_CopyDst;
    WGPUBuffer readBuf = wgpuDeviceCreateBuffer(device, &readDesc);
    CHECK(readBuf != nullptr, "texture copy readback buffer created");

    if (srcTex && dstTex && uploadBuf && readBuf)
    {
        WGPUCommandEncoderDescriptor ceDesc{};
        ceDesc.label = sv("tex_copy_encoder");
        WGPUCommandEncoder encoder = wgpuDeviceCreateCommandEncoder(device, &ceDesc);

        if (encoder)
        {
            WGPUTexelCopyBufferInfo bufSrc{};
            bufSrc.buffer = uploadBuf;
            bufSrc.layout.offset = 0;
            bufSrc.layout.bytesPerRow = kBytesPerRow;
            bufSrc.layout.rowsPerImage = kMip1Dim;

            WGPUTexelCopyTextureInfo texUploadDst{};
            texUploadDst.texture = srcTex;
            texUploadDst.mipLevel = 1;
            texUploadDst.origin = {0, 0, 0};
            texUploadDst.aspect = WGPUTextureAspect_All;

            const WGPUExtent3D mip1Extent{kMip1Dim, kMip1Dim, 1};
            wgpuCommandEncoderCopyBufferToTexture(encoder, &bufSrc, &texUploadDst, &mip1Extent);

            WGPUTexelCopyTextureInfo texCopySrc{};
            texCopySrc.texture = srcTex;
            texCopySrc.mipLevel = 1;
            texCopySrc.origin = {1, 1, 0};
            texCopySrc.aspect = WGPUTextureAspect_All;

            WGPUTexelCopyTextureInfo texCopyDst{};
            texCopyDst.texture = dstTex;
            texCopyDst.mipLevel = 1;
            texCopyDst.origin = {2, 1, 0};
            texCopyDst.aspect = WGPUTextureAspect_All;

            const WGPUExtent3D subExtent{2, 2, 1};
            wgpuCommandEncoderCopyTextureToTexture(encoder, &texCopySrc, &texCopyDst, &subExtent);

            WGPUTexelCopyTextureInfo readSrc{};
            readSrc.texture = dstTex;
            readSrc.mipLevel = 1;
            readSrc.origin = {0, 0, 0};
            readSrc.aspect = WGPUTextureAspect_All;

            WGPUTexelCopyBufferInfo readDst{};
            readDst.buffer = readBuf;
            readDst.layout.offset = 0;
            readDst.layout.bytesPerRow = kBytesPerRow;
            readDst.layout.rowsPerImage = kMip1Dim;

            wgpuCommandEncoderCopyTextureToBuffer(encoder, &readSrc, &readDst, &mip1Extent);
        }

        WGPUCommandBufferDescriptor cbDesc{};
        cbDesc.label = sv("tex_copy_cmd");
        WGPUCommandBuffer cmdBuf = encoder ? wgpuCommandEncoderFinish(encoder, &cbDesc) : nullptr;
        CHECK(cmdBuf != nullptr, "texture copy command buffer finished");

        if (cmdBuf)
        {
            wgpuQueueSubmit(queue, 1, &cmdBuf);

            std::vector<uint8_t> pixels(kStagingSize, 0);
            const bool mapped = ReadbackBuffer(instance, readBuf, pixels.data(), pixels.size());
            CHECK(mapped, "texture copy readback succeeded");

            bool subRegionOk = mapped;
            bool untouchedZeroOk = mapped;
            if (mapped)
            {
                for (uint32_t y = 0; y < kMip1Dim; ++y)
                {
                    for (uint32_t x = 0; x < kMip1Dim; ++x)
                    {
                        const uint8_t *px = pixels.data() + y * kBytesPerRow + x * 4;
                        const bool inDestSubRegion = (x >= 2 && x < 4) && (y >= 1 && y < 3);
                        for (uint32_t c = 0; c < 4; ++c)
                        {
                            if (inDestSubRegion)
                            {
                                const uint8_t exp = patternByte(x - 1, y, c);
                                if (px[c] != exp)
                                {
                                    fprintf(stderr,
                                            "  TEXCOPY MISMATCH at (%u,%u)[%u]: got %u, expected %u\n",
                                            x, y, c, px[c], exp);
                                    subRegionOk = false;
                                }
                            }
                            else if (px[c] != 0)
                            {
                                untouchedZeroOk = false;
                            }
                        }
                    }
                }
            }

            CHECK(subRegionOk, "mip 1 2x2 sub-region copied with exact RGBA bytes");
            CHECK(untouchedZeroOk, "untouched destination mip 1 texels remain zero");
            wgpuCommandBufferRelease(cmdBuf);
        }

        if (encoder)
            wgpuCommandEncoderRelease(encoder);
    }

    if (readBuf)
        wgpuBufferRelease(readBuf);
    if (uploadBuf)
        wgpuBufferRelease(uploadBuf);
    if (dstTex)
        wgpuTextureRelease(dstTex);
    if (srcTex)
        wgpuTextureRelease(srcTex);
}

static WGPURenderPipeline CreateSparseStencilPipeline(WGPUDevice device,
                                                      WGPUPipelineLayout layout,
                                                      WGPUShaderModule shader,
                                                      const char *label,
                                                      const char *fragEntry,
                                                      WGPUCompareFunction stencilCompare,
                                                      WGPUStencilOperation stencilOp)
{
    WGPUColorTargetState targets[2] = {};
    targets[0].format = WGPUTextureFormat_Undefined;
    targets[1].format = WGPUTextureFormat_RGBA8Unorm;
    targets[1].writeMask = WGPUColorWriteMask_All;

    WGPUFragmentState fragment{};
    fragment.module = shader;
    fragment.entryPoint = sv(fragEntry);
    fragment.targetCount = 2;
    fragment.targets = targets;

    WGPUStencilFaceState face{};
    face.compare = stencilCompare;
    face.failOp = stencilOp;
    face.depthFailOp = stencilOp;
    face.passOp = stencilOp;

    WGPUDepthStencilState dsState{};
    dsState.format = WGPUTextureFormat_Depth24PlusStencil8;
    dsState.depthWriteEnabled = WGPUOptionalBool_False;
    dsState.depthCompare = WGPUCompareFunction_Always;
    dsState.stencilFront = face;
    dsState.stencilBack = face;
    dsState.stencilReadMask = 0xFFu;
    dsState.stencilWriteMask = 0u;

    WGPURenderPipelineDescriptor desc{};
    desc.label = sv(label);
    desc.layout = layout;
    desc.vertex.module = shader;
    desc.vertex.entryPoint = sv("vs_main");
    desc.primitive.topology = WGPUPrimitiveTopology_TriangleList;
    desc.primitive.frontFace = WGPUFrontFace_CCW;
    desc.primitive.cullMode = WGPUCullMode_None;
    desc.depthStencil = &dsState;
    desc.multisample.count = 1;
    desc.multisample.mask = 0xFFFFFFFFu;
    desc.multisample.alphaToCoverageEnabled = WGPU_FALSE;
    desc.fragment = &fragment;

    return wgpuDeviceCreateRenderPipeline(device, &desc);
}

static void RunSparseRenderPassAndStencilMaskTest(WGPUInstance instance, WGPUDevice device, WGPUQueue queue)
{
    printf("\n--- 20. Sparse Render Pass + Explicit stencilWriteMask=0 ---\n");

    const char *wgsl = R"(
@vertex fn vs_main(@builtin(vertex_index) idx: u32) -> @builtin(position) vec4f {
    var pos = array<vec2f, 3>(
        vec2f(-1.0, -1.0),
        vec2f(3.0, -1.0),
        vec2f(-1.0, 3.0),
    );
    return vec4f(pos[idx], 0.0, 1.0);
}

@fragment fn fs_blue() -> @location(1) vec4f {
    return vec4f(0.0, 0.0, 1.0, 1.0);
}

@fragment fn fs_green() -> @location(1) vec4f {
    return vec4f(0.0, 1.0, 0.0, 1.0);
}
)";

    constexpr uint32_t kDim = 4;
    constexpr uint32_t kBytesPerRow = 256;
    constexpr uint64_t kReadbackSize = kBytesPerRow * kDim;

    WGPUTextureDescriptor rtDesc{};
    rtDesc.label = sv("sparse_rt");
    rtDesc.usage = WGPUTextureUsage_RenderAttachment | WGPUTextureUsage_CopySrc;
    rtDesc.dimension = WGPUTextureDimension_2D;
    rtDesc.size = {kDim, kDim, 1};
    rtDesc.format = WGPUTextureFormat_RGBA8Unorm;
    rtDesc.mipLevelCount = 1;
    rtDesc.sampleCount = 1;
    WGPUTexture rtTex = wgpuDeviceCreateTexture(device, &rtDesc);
    WGPUTextureView rtView = rtTex ? wgpuTextureCreateView(rtTex, nullptr) : nullptr;
    CHECK(rtTex != nullptr && rtView != nullptr, "sparse render target and view created");

    WGPUTextureDescriptor dsDesc{};
    dsDesc.label = sv("sparse_ds");
    dsDesc.usage = WGPUTextureUsage_RenderAttachment;
    dsDesc.dimension = WGPUTextureDimension_2D;
    dsDesc.size = {kDim, kDim, 1};
    dsDesc.format = WGPUTextureFormat_Depth24PlusStencil8;
    dsDesc.mipLevelCount = 1;
    dsDesc.sampleCount = 1;
    WGPUTexture dsTex = wgpuDeviceCreateTexture(device, &dsDesc);
    WGPUTextureView dsView = dsTex ? wgpuTextureCreateView(dsTex, nullptr) : nullptr;
    CHECK(dsTex != nullptr && dsView != nullptr, "depth-stencil target and view created");

    WGPUBufferDescriptor readDesc{};
    readDesc.label = sv("sparse_readback");
    readDesc.size = kReadbackSize;
    readDesc.usage = WGPUBufferUsage_MapRead | WGPUBufferUsage_CopyDst;
    WGPUBuffer readBuf = wgpuDeviceCreateBuffer(device, &readDesc);

    WGPUShaderModule shader = CreateWgslShader(device, "sparse_rt_shader", wgsl);
    CHECK(shader != nullptr, "sparse render shader created");

    WGPUPipelineLayoutDescriptor plDesc{};
    plDesc.label = sv("sparse_empty_pl");
    WGPUPipelineLayout emptyLayout = wgpuDeviceCreatePipelineLayout(device, &plDesc);

    WGPURenderPipeline noWritePipeline =
        (shader && emptyLayout)
            ? CreateSparseStencilPipeline(device,
                                          emptyLayout,
                                          shader,
                                          "sparse_stencil_mask0_pipeline",
                                          "fs_blue",
                                          WGPUCompareFunction_Always,
                                          WGPUStencilOperation_Replace)
            : nullptr;
    CHECK(noWritePipeline != nullptr, "sparse render pipeline with stencilWriteMask=0 created");

    WGPURenderPipeline verifyPipeline =
        (shader && emptyLayout)
            ? CreateSparseStencilPipeline(device,
                                          emptyLayout,
                                          shader,
                                          "sparse_stencil_verify_pipeline",
                                          "fs_green",
                                          WGPUCompareFunction_Equal,
                                          WGPUStencilOperation_Keep)
            : nullptr;
    CHECK(verifyPipeline != nullptr, "sparse render pipeline for stencil verification created");

    if (rtView && dsView && readBuf && noWritePipeline && verifyPipeline)
    {
        WGPUCommandEncoderDescriptor ceDesc{};
        ceDesc.label = sv("sparse_encoder");
        WGPUCommandEncoder encoder = wgpuDeviceCreateCommandEncoder(device, &ceDesc);

        WGPURenderPassColorAttachment colorAttachments[2] = {};
        colorAttachments[0].view = nullptr;
        colorAttachments[0].depthSlice = WGPU_DEPTH_SLICE_UNDEFINED;
        colorAttachments[1].view = rtView;
        colorAttachments[1].depthSlice = WGPU_DEPTH_SLICE_UNDEFINED;
        colorAttachments[1].loadOp = WGPULoadOp_Clear;
        colorAttachments[1].storeOp = WGPUStoreOp_Store;
        colorAttachments[1].clearValue = {1.0, 0.0, 0.0, 1.0};

        WGPURenderPassDepthStencilAttachment dsAttachment{};
        dsAttachment.view = dsView;
        dsAttachment.depthLoadOp = WGPULoadOp_Clear;
        dsAttachment.depthStoreOp = WGPUStoreOp_Store;
        dsAttachment.depthClearValue = 1.0f;
        dsAttachment.depthReadOnly = WGPU_FALSE;
        dsAttachment.stencilLoadOp = WGPULoadOp_Clear;
        dsAttachment.stencilStoreOp = WGPUStoreOp_Store;
        dsAttachment.stencilClearValue = 0x5Au;
        dsAttachment.stencilReadOnly = WGPU_FALSE;

        WGPURenderPassDescriptor passDesc{};
        passDesc.label = sv("sparse_render_pass");
        passDesc.colorAttachmentCount = 2;
        passDesc.colorAttachments = colorAttachments;
        passDesc.depthStencilAttachment = &dsAttachment;

        WGPURenderPassEncoder pass =
            encoder ? wgpuCommandEncoderBeginRenderPass(encoder, &passDesc) : nullptr;
        CHECK(pass != nullptr, "sparse render pass begun");

        if (pass)
        {
            // Draw 1 attempts to replace stencil with 0xFF; stencilWriteMask=0 must keep 0x5A.
            wgpuRenderPassEncoderSetPipeline(pass, noWritePipeline);
            wgpuRenderPassEncoderSetStencilReference(pass, 0xFFu);
            wgpuRenderPassEncoderDraw(pass, 3, 1, 0, 0);

            // Draw 2 writes green to location(1) only if stencil remained 0x5A.
            wgpuRenderPassEncoderSetPipeline(pass, verifyPipeline);
            wgpuRenderPassEncoderSetStencilReference(pass, 0x5Au);
            wgpuRenderPassEncoderDraw(pass, 3, 1, 0, 0);
            wgpuRenderPassEncoderEnd(pass);
        }

        if (encoder)
        {
            WGPUTexelCopyTextureInfo copySrc{};
            copySrc.texture = rtTex;
            copySrc.mipLevel = 0;
            copySrc.origin = {0, 0, 0};
            copySrc.aspect = WGPUTextureAspect_All;

            WGPUTexelCopyBufferInfo copyDst{};
            copyDst.buffer = readBuf;
            copyDst.layout.offset = 0;
            copyDst.layout.bytesPerRow = kBytesPerRow;
            copyDst.layout.rowsPerImage = kDim;

            const WGPUExtent3D extent{kDim, kDim, 1};
            wgpuCommandEncoderCopyTextureToBuffer(encoder, &copySrc, &copyDst, &extent);
        }

        WGPUCommandBufferDescriptor cbDesc{};
        cbDesc.label = sv("sparse_cmd");
        WGPUCommandBuffer cmdBuf = encoder ? wgpuCommandEncoderFinish(encoder, &cbDesc) : nullptr;
        CHECK(cmdBuf != nullptr, "sparse render pass command buffer finished");

        if (cmdBuf)
        {
            wgpuQueueSubmit(queue, 1, &cmdBuf);

            std::vector<uint8_t> pixels(kReadbackSize, 0);
            const bool mapped = ReadbackBuffer(instance, readBuf, pixels.data(), pixels.size());
            CHECK(mapped, "sparse render pass readback succeeded");

            const uint8_t *px = pixels.data() + 2 * kBytesPerRow + 2 * 4;
            const bool isGreen = mapped &&
                                 px[0] == 0 &&
                                 px[1] == 255 &&
                                 px[2] == 0 &&
                                 px[3] == 255;
            if (mapped && !isGreen)
            {
                fprintf(stderr,
                        "  SPARSE RT MISMATCH at (2,2): got (%u, %u, %u, %u), expected (0, 255, 0, 255)\n",
                        px[0], px[1], px[2], px[3]);
            }
            CHECK(isGreen, "sparse colorAttachments[1] pixel (2,2) is green with stencilWriteMask=0 preserved");
            wgpuCommandBufferRelease(cmdBuf);
        }

        if (pass)
            wgpuRenderPassEncoderRelease(pass);
        if (encoder)
            wgpuCommandEncoderRelease(encoder);
    }

    if (verifyPipeline)
        wgpuRenderPipelineRelease(verifyPipeline);
    if (noWritePipeline)
        wgpuRenderPipelineRelease(noWritePipeline);
    if (emptyLayout)
        wgpuPipelineLayoutRelease(emptyLayout);
    if (shader)
        wgpuShaderModuleRelease(shader);
    if (readBuf)
        wgpuBufferRelease(readBuf);
    if (dsView)
        wgpuTextureViewRelease(dsView);
    if (dsTex)
        wgpuTextureRelease(dsTex);
    if (rtView)
        wgpuTextureViewRelease(rtView);
    if (rtTex)
        wgpuTextureRelease(rtTex);
}

static WGPUBuffer CreateFilledStagingBuffer(WGPUDevice device,
                                            WGPUQueue queue,
                                            const char *label,
                                            const void *data,
                                            size_t size)
{
    WGPUBufferDescriptor desc{};
    desc.label = sv(label);
    desc.size = size;
    desc.usage = WGPUBufferUsage_CopySrc | WGPUBufferUsage_CopyDst;

    WGPUBuffer buf = wgpuDeviceCreateBuffer(device, &desc);
    if (buf && data && size > 0)
        wgpuQueueWriteBuffer(queue, buf, 0, data, size);

    return buf;
}

static bool RunIndirectDispatchOffsets(WGPUInstance instance,
                                       WGPUDevice device,
                                       WGPUQueue queue,
                                       WGPUComputePipeline pipeline,
                                       WGPUBindGroup bg,
                                       WGPUBuffer indirectBuf,
                                       WGPUBuffer outBuf,
                                       WGPUBuffer readBuf,
                                       const uint64_t *offsets,
                                       size_t offsetCount,
                                       uint32_t &outWord0)
{
    const uint32_t zeros[4] = {};
    wgpuQueueWriteBuffer(queue, outBuf, 0, zeros, sizeof(zeros));

    WGPUCommandEncoderDescriptor ceDesc{};
    ceDesc.label = sv("indirect_val_encoder");
    WGPUCommandEncoder encoder = wgpuDeviceCreateCommandEncoder(device, &ceDesc);

    WGPUComputePassDescriptor passDesc{};
    passDesc.label = sv("indirect_val_pass");
    WGPUComputePassEncoder pass =
        encoder ? wgpuCommandEncoderBeginComputePass(encoder, &passDesc) : nullptr;

    if (pass)
    {
        wgpuComputePassEncoderSetPipeline(pass, pipeline);
        wgpuComputePassEncoderSetBindGroup(pass, 0, bg, 0, nullptr);
        for (size_t i = 0; i < offsetCount; ++i)
            wgpuComputePassEncoderDispatchWorkgroupsIndirect(pass, indirectBuf, offsets[i]);

        wgpuComputePassEncoderEnd(pass);
    }

    if (encoder)
        wgpuCommandEncoderCopyBufferToBuffer(encoder, outBuf, 0, readBuf, 0, sizeof(zeros));

    WGPUCommandBufferDescriptor cbDesc{};
    cbDesc.label = sv("indirect_val_cmd");
    WGPUCommandBuffer cmdBuf = encoder ? wgpuCommandEncoderFinish(encoder, &cbDesc) : nullptr;

    bool mapped = false;
    if (cmdBuf)
    {
        wgpuQueueSubmit(queue, 1, &cmdBuf);

        uint32_t actual[4] = {};
        mapped = ReadbackBuffer(instance, readBuf, actual, sizeof(actual));
        if (mapped)
            outWord0 = actual[0];

        wgpuCommandBufferRelease(cmdBuf);
    }

    if (pass)
        wgpuComputePassEncoderRelease(pass);
    if (encoder)
        wgpuCommandEncoderRelease(encoder);

    return mapped;
}

static void RunDispatchIndirectValidationTest(WGPUInstance instance, WGPUDevice device, WGPUQueue queue)
{
    printf("\n--- 21. DispatchWorkgroupsIndirect Validation & Overflow Skip ---\n");

    WGPULimits deviceLimits{};
    const WGPUStatus limitsStatus = wgpuDeviceGetLimits(device, &deviceLimits);
    const uint32_t maxDim = deviceLimits.maxComputeWorkgroupsPerDimension;
    CHECK(limitsStatus == WGPUStatus_Success && maxDim > 0,
          "wgpuDeviceGetLimits returns maxComputeWorkgroupsPerDimension");

    const char *wgsl = R"(
@group(0) @binding(0) var<storage, read_write> outBuf: array<u32, 4>;
@compute @workgroup_size(1)
fn main(@builtin(workgroup_index) wi: u32) {
    if (wi == 0u) {
        outBuf[0] = 0xDEADBEEFu;
    }
}
)";

    const bool canTestOversized =
        (limitsStatus == WGPUStatus_Success && maxDim > 0 && maxDim < UINT32_MAX);
    const bool canTestOverflow =
        (limitsStatus == WGPUStatus_Success &&
         (static_cast<uint64_t>(maxDim) * static_cast<uint64_t>(maxDim) * 2ull) > 0xFFFFFFFFull);

    const uint32_t indirectArgs[9] = {
        canTestOversized ? (maxDim + 1u) : 0u,
        1u,
        1u,
        maxDim,
        maxDim,
        2u,
        1u,
        1u,
        1u,
    };
    const uint64_t outSize = 4 * sizeof(uint32_t);

    WGPUBufferDescriptor indirectDesc{};
    indirectDesc.label = sv("indirect_val_args");
    indirectDesc.size = sizeof(indirectArgs);
    indirectDesc.usage = WGPUBufferUsage_Indirect | WGPUBufferUsage_CopyDst;
    WGPUBuffer indirectBuf = wgpuDeviceCreateBuffer(device, &indirectDesc);
    CHECK(indirectBuf != nullptr, "indirect validation args buffer created");

    if (indirectBuf)
        wgpuQueueWriteBuffer(queue, indirectBuf, 0, indirectArgs, sizeof(indirectArgs));

    WGPUBufferDescriptor outDesc{};
    outDesc.label = sv("indirect_val_output");
    outDesc.size = outSize;
    outDesc.usage = WGPUBufferUsage_Storage | WGPUBufferUsage_CopySrc | WGPUBufferUsage_CopyDst;
    WGPUBuffer outBuf = wgpuDeviceCreateBuffer(device, &outDesc);

    WGPUBufferDescriptor readDesc{};
    readDesc.label = sv("indirect_val_readback");
    readDesc.size = outSize;
    readDesc.usage = WGPUBufferUsage_MapRead | WGPUBufferUsage_CopyDst;
    WGPUBuffer readBuf = wgpuDeviceCreateBuffer(device, &readDesc);

    WGPUShaderModule shader = CreateWgslShader(device, "indirect_val_shader", wgsl);
    CHECK(shader != nullptr, "indirect validation compute shader created");

    WGPUBindGroupLayoutEntry bglEntry{};
    bglEntry.binding = 0;
    bglEntry.visibility = WGPUShaderStage_Compute;
    bglEntry.buffer.type = WGPUBufferBindingType_Storage;
    bglEntry.buffer.minBindingSize = outSize;

    WGPUBindGroupLayoutDescriptor bglDesc{};
    bglDesc.label = sv("indirect_val_bgl");
    bglDesc.entryCount = 1;
    bglDesc.entries = &bglEntry;
    WGPUBindGroupLayout bgl = wgpuDeviceCreateBindGroupLayout(device, &bglDesc);

    WGPUPipelineLayoutDescriptor plDesc{};
    plDesc.label = sv("indirect_val_pl");
    plDesc.bindGroupLayoutCount = 1;
    plDesc.bindGroupLayouts = &bgl;
    WGPUPipelineLayout pl = bgl ? wgpuDeviceCreatePipelineLayout(device, &plDesc) : nullptr;

    WGPUComputePipelineDescriptor cpDesc{};
    cpDesc.label = sv("indirect_val_pipeline");
    cpDesc.layout = pl;
    cpDesc.compute.module = shader;
    cpDesc.compute.entryPoint = sv("main");
    WGPUComputePipeline pipeline =
        (shader && pl) ? wgpuDeviceCreateComputePipeline(device, &cpDesc) : nullptr;
    CHECK(pipeline != nullptr, "indirect validation compute pipeline created");

    WGPUBindGroupEntry bgEntry{};
    bgEntry.binding = 0;
    bgEntry.buffer = outBuf;
    bgEntry.offset = 0;
    bgEntry.size = outSize;

    WGPUBindGroupDescriptor bgDesc{};
    bgDesc.label = sv("indirect_val_bg");
    bgDesc.layout = bgl;
    bgDesc.entryCount = 1;
    bgDesc.entries = &bgEntry;
    WGPUBindGroup bg = (bgl && outBuf) ? wgpuDeviceCreateBindGroup(device, &bgDesc) : nullptr;

    if (pipeline && bg && indirectBuf && outBuf && readBuf)
    {
        if (canTestOversized)
        {
            const uint64_t offset = 0;
            uint32_t word0 = 0xFFFFFFFFu;
            const bool mapped = RunIndirectDispatchOffsets(
                instance, device, queue, pipeline, bg, indirectBuf, outBuf, readBuf, &offset, 1, word0);
            if (mapped && word0 != 0u)
                fprintf(stderr, "  INDIRECT OVERSIZED MISMATCH: got 0x%08X, expected 0x00000000\n", word0);
            CHECK(mapped && word0 == 0u,
                  "oversized indirect dispatch (maxDim+1) skipped (outBuf[0] == 0)");
        }

        if (canTestOverflow)
        {
            const uint64_t offset = 12;
            uint32_t word0 = 0xFFFFFFFFu;
            const bool mapped = RunIndirectDispatchOffsets(
                instance, device, queue, pipeline, bg, indirectBuf, outBuf, readBuf, &offset, 1, word0);
            if (mapped && word0 != 0u)
                fprintf(stderr, "  INDIRECT OVERFLOW MISMATCH: got 0x%08X, expected 0x00000000\n", word0);
            CHECK(mapped && word0 == 0u,
                  "overflowing workgroup_index indirect dispatch at offset 12 skipped (outBuf[0] == 0)");
        }

        uint64_t seqOffsets[3] = {};
        size_t seqCount = 0;
        if (canTestOversized)
            seqOffsets[seqCount++] = 0;
        if (canTestOverflow)
            seqOffsets[seqCount++] = 12;
        seqOffsets[seqCount++] = 24;

        uint32_t word0 = 0u;
        const bool mapped = RunIndirectDispatchOffsets(
            instance, device, queue, pipeline, bg, indirectBuf, outBuf, readBuf, seqOffsets, seqCount, word0);
        if (mapped && word0 != 0xDEADBEEFu)
            fprintf(stderr, "  INDIRECT VALID MISMATCH: got 0x%08X, expected 0xDEADBEEF\n", word0);
        CHECK(mapped && word0 == 0xDEADBEEFu,
              "valid indirect dispatch after skipped dispatches writes 0xDEADBEEF");
    }

    if (bg)
        wgpuBindGroupRelease(bg);
    if (pipeline)
        wgpuComputePipelineRelease(pipeline);
    if (pl)
        wgpuPipelineLayoutRelease(pl);
    if (bgl)
        wgpuBindGroupLayoutRelease(bgl);
    if (shader)
        wgpuShaderModuleRelease(shader);
    if (readBuf)
        wgpuBufferRelease(readBuf);
    if (outBuf)
        wgpuBufferRelease(outBuf);
    if (indirectBuf)
        wgpuBufferRelease(indirectBuf);
}

static void RunStagedCopyTextureToBufferPaddingTest(WGPUInstance instance, WGPUDevice device, WGPUQueue queue)
{
    printf("\n--- 22. Staged CopyTextureToBuffer Destination Padding Preservation ---\n");

    constexpr uint32_t kDim = 4;
    constexpr uint32_t kRowBytes = kDim * 4;
    constexpr uint32_t kBytesPerRow = 256;
    constexpr uint64_t kDstOffset = 4;
    constexpr uint64_t kBufSize = kDstOffset + static_cast<uint64_t>(kDim) * kBytesPerRow;
    constexpr uint8_t kSentinel = 0xAAu;

    WGPUTextureDescriptor texDesc{};
    texDesc.label = sv("staged_t2b_tex");
    texDesc.usage = WGPUTextureUsage_CopySrc | WGPUTextureUsage_CopyDst;
    texDesc.dimension = WGPUTextureDimension_2D;
    texDesc.size = {kDim, kDim, 1};
    texDesc.format = WGPUTextureFormat_RGBA8Unorm;
    texDesc.mipLevelCount = 1;
    texDesc.sampleCount = 1;
    WGPUTexture tex = wgpuDeviceCreateTexture(device, &texDesc);
    CHECK(tex != nullptr, "staged copyTextureToBuffer source texture created");

    std::vector<uint8_t> uploadPixels(static_cast<size_t>(kDim) * kRowBytes, 0);
    for (uint32_t y = 0; y < kDim; ++y)
    {
        for (uint32_t x = 0; x < kDim; ++x)
        {
            uint8_t *px = uploadPixels.data() + y * kRowBytes + x * 4;
            px[0] = static_cast<uint8_t>(x * 16u + y);
            px[1] = static_cast<uint8_t>(y * 32u);
            px[2] = 0x55u;
            px[3] = 0xFFu;
        }
    }

    const WGPUExtent3D extent{kDim, kDim, 1};
    if (tex)
    {
        WGPUTexelCopyTextureInfo writeDst{};
        writeDst.texture = tex;
        writeDst.mipLevel = 0;
        writeDst.origin = {0, 0, 0};
        writeDst.aspect = WGPUTextureAspect_All;

        WGPUTexelCopyBufferLayout writeLayout{};
        writeLayout.offset = 0;
        writeLayout.bytesPerRow = kRowBytes;
        writeLayout.rowsPerImage = kDim;

        wgpuQueueWriteTexture(queue, &writeDst, uploadPixels.data(), uploadPixels.size(), &writeLayout, &extent);
    }

    std::vector<uint8_t> sentinelBytes(static_cast<size_t>(kBufSize), kSentinel);
    WGPUBuffer sentinelBuf =
        CreateFilledStagingBuffer(device, queue, "staged_t2b_sentinel", sentinelBytes.data(), sentinelBytes.size());

    WGPUBufferDescriptor readDesc{};
    readDesc.label = sv("staged_t2b_readback");
    readDesc.size = kBufSize;
    readDesc.usage = WGPUBufferUsage_CopyDst | WGPUBufferUsage_MapRead;
    WGPUBuffer readBuf = wgpuDeviceCreateBuffer(device, &readDesc);
    CHECK(sentinelBuf != nullptr && readBuf != nullptr, "staged copyTextureToBuffer buffers created");

    if (tex && sentinelBuf && readBuf)
    {
        WGPUCommandEncoderDescriptor ceDesc{};
        ceDesc.label = sv("staged_t2b_encoder");
        WGPUCommandEncoder encoder = wgpuDeviceCreateCommandEncoder(device, &ceDesc);

        if (encoder)
        {
            wgpuCommandEncoderCopyBufferToBuffer(encoder, sentinelBuf, 0, readBuf, 0, kBufSize);

            WGPUTexelCopyTextureInfo copySrc{};
            copySrc.texture = tex;
            copySrc.mipLevel = 0;
            copySrc.origin = {0, 0, 0};
            copySrc.aspect = WGPUTextureAspect_All;

            WGPUTexelCopyBufferInfo copyDst{};
            copyDst.buffer = readBuf;
            copyDst.layout.offset = kDstOffset;
            copyDst.layout.bytesPerRow = kBytesPerRow;
            copyDst.layout.rowsPerImage = kDim;

            wgpuCommandEncoderCopyTextureToBuffer(encoder, &copySrc, &copyDst, &extent);
        }

        WGPUCommandBufferDescriptor cbDesc{};
        cbDesc.label = sv("staged_t2b_cmd");
        WGPUCommandBuffer cmdBuf = encoder ? wgpuCommandEncoderFinish(encoder, &cbDesc) : nullptr;
        CHECK(cmdBuf != nullptr, "staged copyTextureToBuffer command buffer finished");

        if (cmdBuf)
        {
            wgpuQueueSubmit(queue, 1, &cmdBuf);

            std::vector<uint8_t> actual(static_cast<size_t>(kBufSize), 0);
            const bool mapped = ReadbackBuffer(instance, readBuf, actual.data(), actual.size());
            CHECK(mapped, "staged copyTextureToBuffer readback succeeded");

            bool leadingOk = mapped;
            bool pixelsOk = mapped;
            bool paddingOk = mapped;
            if (mapped)
            {
                for (uint64_t i = 0; i < kDstOffset; ++i)
                {
                    if (actual[static_cast<size_t>(i)] != kSentinel)
                    {
                        fprintf(stderr, "  STAGED T2B LEADING MISMATCH at [%llu]: got 0x%02X, expected 0x%02X\n",
                                static_cast<unsigned long long>(i),
                                actual[static_cast<size_t>(i)],
                                kSentinel);
                        leadingOk = false;
                        break;
                    }
                }

                for (uint32_t y = 0; y < kDim; ++y)
                {
                    const size_t rowStart = static_cast<size_t>(kDstOffset) + static_cast<size_t>(y) * kBytesPerRow;
                    for (uint32_t b = 0; b < kRowBytes; ++b)
                    {
                        const uint8_t got = actual[rowStart + b];
                        const uint8_t exp = uploadPixels[static_cast<size_t>(y) * kRowBytes + b];
                        if (got != exp)
                        {
                            fprintf(stderr, "  STAGED T2B PIXEL MISMATCH row %u byte %u: got 0x%02X, expected 0x%02X\n",
                                    y, b, got, exp);
                            pixelsOk = false;
                            break;
                        }
                    }

                    for (uint32_t b = kRowBytes; b < kBytesPerRow; ++b)
                    {
                        const uint8_t got = actual[rowStart + b];
                        if (got != kSentinel)
                        {
                            fprintf(stderr,
                                    "  STAGED T2B PADDING CLOBBERED row %u byte %u: got 0x%02X, expected 0x%02X\n",
                                    y, b, got, kSentinel);
                            paddingOk = false;
                            break;
                        }
                    }
                }
            }

            CHECK(leadingOk, "leading 4 bytes before dstOffset remain 0xAA");
            CHECK(pixelsOk, "all 4x4 RGBA8Unorm pixels match uploaded pattern at dstOffset=4");
            CHECK(paddingOk, "all 240 row-padding bytes per row remain 0xAA");
            wgpuCommandBufferRelease(cmdBuf);
        }

        if (encoder)
            wgpuCommandEncoderRelease(encoder);
    }

    if (readBuf)
        wgpuBufferRelease(readBuf);
    if (sentinelBuf)
        wgpuBufferRelease(sentinelBuf);
    if (tex)
        wgpuTextureRelease(tex);
}

static bool ReadbackDepthMip(WGPUInstance instance,
                             WGPUDevice device,
                             WGPUQueue queue,
                             WGPUTexture srcTex,
                             uint32_t mipLevel,
                             uint32_t dim,
                             uint64_t dstOffset,
                             uint32_t bytesPerRow,
                             uint8_t sentinelByte,
                             std::vector<uint8_t> &outBytes)
{
    const uint64_t bufSize = dstOffset + static_cast<uint64_t>(dim) * bytesPerRow;
    std::vector<uint8_t> sentinelData(static_cast<size_t>(bufSize), sentinelByte);
    WGPUBuffer sentinelBuf =
        CreateFilledStagingBuffer(device, queue, "ds_read_sentinel", sentinelData.data(), sentinelData.size());

    WGPUBufferDescriptor readDesc{};
    readDesc.label = sv("ds_readback");
    readDesc.size = bufSize;
    readDesc.usage = WGPUBufferUsage_CopyDst | WGPUBufferUsage_MapRead;
    WGPUBuffer readBuf = wgpuDeviceCreateBuffer(device, &readDesc);

    bool mapped = false;
    if (sentinelBuf && readBuf)
    {
        WGPUCommandEncoderDescriptor ceDesc{};
        ceDesc.label = sv("ds_read_encoder");
        WGPUCommandEncoder encoder = wgpuDeviceCreateCommandEncoder(device, &ceDesc);

        if (encoder)
        {
            wgpuCommandEncoderCopyBufferToBuffer(encoder, sentinelBuf, 0, readBuf, 0, bufSize);

            WGPUTexelCopyTextureInfo copySrc{};
            copySrc.texture = srcTex;
            copySrc.mipLevel = mipLevel;
            copySrc.origin = {0, 0, 0};
            copySrc.aspect = WGPUTextureAspect_DepthOnly;

            WGPUTexelCopyBufferInfo copyDst{};
            copyDst.buffer = readBuf;
            copyDst.layout.offset = dstOffset;
            copyDst.layout.bytesPerRow = bytesPerRow;
            copyDst.layout.rowsPerImage = dim;

            const WGPUExtent3D extent{dim, dim, 1};
            wgpuCommandEncoderCopyTextureToBuffer(encoder, &copySrc, &copyDst, &extent);
        }

        WGPUCommandBufferDescriptor cbDesc{};
        cbDesc.label = sv("ds_read_cmd");
        WGPUCommandBuffer cmdBuf = encoder ? wgpuCommandEncoderFinish(encoder, &cbDesc) : nullptr;
        if (cmdBuf)
        {
            wgpuQueueSubmit(queue, 1, &cmdBuf);
            outBytes.assign(static_cast<size_t>(bufSize), 0);
            mapped = ReadbackBuffer(instance, readBuf, outBytes.data(), outBytes.size());
            wgpuCommandBufferRelease(cmdBuf);
        }

        if (encoder)
            wgpuCommandEncoderRelease(encoder);
    }

    if (readBuf)
        wgpuBufferRelease(readBuf);
    if (sentinelBuf)
        wgpuBufferRelease(sentinelBuf);

    return mapped;
}

static bool VerifyDepthRowsZero(const std::vector<uint8_t> &bytes,
                                uint32_t dim,
                                uint64_t offset,
                                uint32_t bytesPerRow,
                                const char *tag)
{
    for (uint32_t y = 0; y < dim; ++y)
    {
        const size_t rowStart = static_cast<size_t>(offset) + static_cast<size_t>(y) * bytesPerRow;
        for (uint32_t x = 0; x < dim; ++x)
        {
            uint32_t bits = 0;
            std::memcpy(&bits, bytes.data() + rowStart + static_cast<size_t>(x) * 4, sizeof(bits));
            if (bits != 0u)
            {
                fprintf(stderr, "  %s MISMATCH at (%u,%u): got 0x%08X, expected 0x00000000\n", tag, x, y, bits);
                return false;
            }
        }
    }

    return true;
}

static void RunDepth32CopySubtests(WGPUInstance instance, WGPUDevice device, WGPUQueue queue)
{
    constexpr uint32_t kMip0Dim = 4;
    constexpr uint32_t kMip1Dim = 2;
    constexpr uint32_t kBytesPerRow = 256;

    WGPUTextureDescriptor dsDesc{};
    dsDesc.usage = WGPUTextureUsage_CopySrc | WGPUTextureUsage_CopyDst;
    dsDesc.dimension = WGPUTextureDimension_2D;
    dsDesc.size = {kMip0Dim, kMip0Dim, 1};
    dsDesc.format = WGPUTextureFormat_Depth32Float;
    dsDesc.mipLevelCount = 2;
    dsDesc.sampleCount = 1;

    dsDesc.label = sv("ds32_no_rt_1");
    WGPUTexture dsTex1 = wgpuDeviceCreateTexture(device, &dsDesc);
    dsDesc.label = sv("ds32_no_rt_2");
    WGPUTexture dsTex2 = wgpuDeviceCreateTexture(device, &dsDesc);
    CHECK(dsTex1 != nullptr && dsTex2 != nullptr,
          "non-RenderAttachment 2-mip Depth32Float textures created");

    if (dsTex1 && dsTex2)
    {
        // Test A: lazy zero-init + direct full mip 0 copyTextureToBuffer (offset=0).
        std::vector<uint8_t> mip0Bytes;
        const bool mappedA = ReadbackDepthMip(
            instance, device, queue, dsTex1, 0, kMip0Dim, 0, kBytesPerRow, 0xFFu, mip0Bytes);
        const bool zerosA = mappedA && VerifyDepthRowsZero(mip0Bytes, kMip0Dim, 0, kBytesPerRow, "DS32 TEST A");
        CHECK(zerosA, "Depth32Float mip 0 lazy zero-init + direct copyTextureToBuffer reads 16x 0.0f");

        // Test B: non-zero mip 1 (2x2) + staged copyTextureToBuffer (offset=4) + padding preservation.
        constexpr uint64_t kStagedOffset = 4;
        constexpr uint8_t kSentinel = 0xAAu;
        constexpr uint32_t kMip1RowBytes = kMip1Dim * 4;

        std::vector<uint8_t> mip1Bytes;
        const bool mappedB = ReadbackDepthMip(
            instance, device, queue, dsTex1, 1, kMip1Dim, kStagedOffset, kBytesPerRow, kSentinel, mip1Bytes);
        const bool zerosB =
            mappedB && VerifyDepthRowsZero(mip1Bytes, kMip1Dim, kStagedOffset, kBytesPerRow, "DS32 TEST B");

        bool paddingB = mappedB;
        if (mappedB)
        {
            for (uint64_t i = 0; i < kStagedOffset; ++i)
            {
                if (mip1Bytes[static_cast<size_t>(i)] != kSentinel)
                {
                    fprintf(stderr, "  DS32 TEST B LEADING MISMATCH at [%llu]: got 0x%02X, expected 0x%02X\n",
                            static_cast<unsigned long long>(i),
                            mip1Bytes[static_cast<size_t>(i)],
                            kSentinel);
                    paddingB = false;
                    break;
                }
            }

            for (uint32_t y = 0; y < kMip1Dim && paddingB; ++y)
            {
                const size_t rowStart =
                    static_cast<size_t>(kStagedOffset) + static_cast<size_t>(y) * kBytesPerRow;
                for (uint32_t b = kMip1RowBytes; b < kBytesPerRow; ++b)
                {
                    if (mip1Bytes[rowStart + b] != kSentinel)
                    {
                        fprintf(stderr,
                                "  DS32 TEST B PADDING CLOBBERED row %u byte %u: got 0x%02X, expected 0x%02X\n",
                                y, b, mip1Bytes[rowStart + b], kSentinel);
                        paddingB = false;
                        break;
                    }
                }
            }
        }

        CHECK(zerosB, "Depth32Float mip 1 staged copyTextureToBuffer reads 4x 0.0f");
        CHECK(paddingB, "Depth32Float mip 1 staged readback preserves leading 4 bytes and 248 padding bytes/row");

        // Test C: full-mip copyTextureToTexture dsTex1 -> dsTex2 (mip 0 4x4) + readback.
        WGPUCommandEncoderDescriptor ceDesc{};
        ceDesc.label = sv("ds32_t2t_encoder");
        WGPUCommandEncoder encoder = wgpuDeviceCreateCommandEncoder(device, &ceDesc);

        if (encoder)
        {
            WGPUTexelCopyTextureInfo t2tSrc{};
            t2tSrc.texture = dsTex1;
            t2tSrc.mipLevel = 0;
            t2tSrc.origin = {0, 0, 0};
            t2tSrc.aspect = WGPUTextureAspect_All;

            WGPUTexelCopyTextureInfo t2tDst{};
            t2tDst.texture = dsTex2;
            t2tDst.mipLevel = 0;
            t2tDst.origin = {0, 0, 0};
            t2tDst.aspect = WGPUTextureAspect_All;

            const WGPUExtent3D mip0Extent{kMip0Dim, kMip0Dim, 1};
            wgpuCommandEncoderCopyTextureToTexture(encoder, &t2tSrc, &t2tDst, &mip0Extent);
        }

        WGPUCommandBufferDescriptor cbDesc{};
        cbDesc.label = sv("ds32_t2t_cmd");
        WGPUCommandBuffer cmdBuf = encoder ? wgpuCommandEncoderFinish(encoder, &cbDesc) : nullptr;
        CHECK(cmdBuf != nullptr, "Depth32Float copyTextureToTexture command buffer finished");

        if (cmdBuf)
        {
            wgpuQueueSubmit(queue, 1, &cmdBuf);
            wgpuCommandBufferRelease(cmdBuf);

            std::vector<uint8_t> dstBytes;
            const bool mappedC = ReadbackDepthMip(
                instance, device, queue, dsTex2, 0, kMip0Dim, 0, kBytesPerRow, 0xFFu, dstBytes);
            const bool zerosC =
                mappedC && VerifyDepthRowsZero(dstBytes, kMip0Dim, 0, kBytesPerRow, "DS32 TEST C");
            CHECK(zerosC, "Depth32Float copyTextureToTexture dsTex1 -> dsTex2 reads 16x 0.0f");
        }

        if (encoder)
            wgpuCommandEncoderRelease(encoder);
    }

    if (dsTex2)
        wgpuTextureRelease(dsTex2);
    if (dsTex1)
        wgpuTextureRelease(dsTex1);
}

static bool ReadbackStencilMip(WGPUInstance instance,
                               WGPUDevice device,
                               WGPUQueue queue,
                               WGPUTexture dsTex,
                               WGPUBuffer sentinelBuf,
                               WGPUBuffer readBuf,
                               uint32_t dim,
                               uint32_t bytesPerRow,
                               WGPUBuffer optionalUploadBuf,
                               uint64_t uploadOffset,
                               std::vector<uint8_t> &outBytes)
{
    const uint64_t readSize = static_cast<uint64_t>(dim) * bytesPerRow;
    const WGPUExtent3D extent{dim, dim, 1};

    WGPUCommandEncoderDescriptor ceDesc{};
    ceDesc.label = sv("ds24s8_stencil_encoder");
    WGPUCommandEncoder encoder = wgpuDeviceCreateCommandEncoder(device, &ceDesc);

    if (encoder)
    {
        if (optionalUploadBuf)
        {
            WGPUTexelCopyBufferInfo b2tSrc{};
            b2tSrc.buffer = optionalUploadBuf;
            b2tSrc.layout.offset = uploadOffset;
            b2tSrc.layout.bytesPerRow = bytesPerRow;
            b2tSrc.layout.rowsPerImage = dim;

            WGPUTexelCopyTextureInfo b2tDst{};
            b2tDst.texture = dsTex;
            b2tDst.mipLevel = 0;
            b2tDst.origin = {0, 0, 0};
            b2tDst.aspect = WGPUTextureAspect_StencilOnly;

            wgpuCommandEncoderCopyBufferToTexture(encoder, &b2tSrc, &b2tDst, &extent);
        }

        wgpuCommandEncoderCopyBufferToBuffer(encoder, sentinelBuf, 0, readBuf, 0, readSize);

        WGPUTexelCopyTextureInfo t2bSrc{};
        t2bSrc.texture = dsTex;
        t2bSrc.mipLevel = 0;
        t2bSrc.origin = {0, 0, 0};
        t2bSrc.aspect = WGPUTextureAspect_StencilOnly;

        WGPUTexelCopyBufferInfo t2bDst{};
        t2bDst.buffer = readBuf;
        t2bDst.layout.offset = 0;
        t2bDst.layout.bytesPerRow = bytesPerRow;
        t2bDst.layout.rowsPerImage = dim;

        wgpuCommandEncoderCopyTextureToBuffer(encoder, &t2bSrc, &t2bDst, &extent);
    }

    WGPUCommandBufferDescriptor cbDesc{};
    cbDesc.label = sv("ds24s8_stencil_cmd");
    WGPUCommandBuffer cmdBuf = encoder ? wgpuCommandEncoderFinish(encoder, &cbDesc) : nullptr;

    bool mapped = false;
    if (cmdBuf)
    {
        wgpuQueueSubmit(queue, 1, &cmdBuf);
        outBytes.assign(static_cast<size_t>(readSize), 0);
        mapped = ReadbackBuffer(instance, readBuf, outBytes.data(), outBytes.size());
        wgpuCommandBufferRelease(cmdBuf);
    }

    if (encoder)
        wgpuCommandEncoderRelease(encoder);

    return mapped;
}

static void RunStencilCopySubtest(WGPUInstance instance, WGPUDevice device, WGPUQueue queue)
{
    constexpr uint32_t kDim = 4;
    constexpr uint32_t kBytesPerRow = 256;
    constexpr uint64_t kReadSize = static_cast<uint64_t>(kDim) * kBytesPerRow;
    constexpr uint64_t kStagedOffset = 4;
    constexpr uint64_t kUploadSize = kStagedOffset + kReadSize;

    WGPUTextureDescriptor dsDesc{};
    dsDesc.label = sv("ds24s8_no_rt");
    dsDesc.usage = WGPUTextureUsage_CopySrc | WGPUTextureUsage_CopyDst;
    dsDesc.dimension = WGPUTextureDimension_2D;
    dsDesc.size = {kDim, kDim, 1};
    dsDesc.format = WGPUTextureFormat_Depth24PlusStencil8;
    dsDesc.mipLevelCount = 1;
    dsDesc.sampleCount = 1;
    WGPUTexture dsTex = wgpuDeviceCreateTexture(device, &dsDesc);
    CHECK(dsTex != nullptr, "non-RenderAttachment Depth24PlusStencil8 texture created");

    std::vector<uint8_t> sentinelData(static_cast<size_t>(kReadSize), 0xFFu);
    WGPUBuffer sentinelBuf =
        CreateFilledStagingBuffer(device, queue, "ds24s8_sentinel", sentinelData.data(), sentinelData.size());

    WGPUBufferDescriptor readDesc{};
    readDesc.label = sv("ds24s8_readback");
    readDesc.size = kReadSize;
    readDesc.usage = WGPUBufferUsage_CopyDst | WGPUBufferUsage_MapRead;
    WGPUBuffer readBuf = wgpuDeviceCreateBuffer(device, &readDesc);

    WGPUBufferDescriptor uploadDesc{};
    uploadDesc.label = sv("ds24s8_stencil_upload");
    uploadDesc.size = kUploadSize;
    uploadDesc.usage = WGPUBufferUsage_CopySrc | WGPUBufferUsage_CopyDst;
    WGPUBuffer uploadBuf = wgpuDeviceCreateBuffer(device, &uploadDesc);

    if (dsTex && sentinelBuf && readBuf && uploadBuf)
    {
        // D1: lazy zero-init readback on StencilOnly aspect.
        std::vector<uint8_t> stencilBytes;
        const bool mappedZero = ReadbackStencilMip(
            instance, device, queue, dsTex, sentinelBuf, readBuf, kDim, kBytesPerRow, nullptr, 0, stencilBytes);

        bool zeroOk = mappedZero;
        if (mappedZero)
        {
            for (uint32_t y = 0; y < kDim && zeroOk; ++y)
            {
                for (uint32_t x = 0; x < kDim; ++x)
                {
                    const uint8_t got = stencilBytes[static_cast<size_t>(y) * kBytesPerRow + x];
                    if (got != 0u)
                    {
                        fprintf(stderr, "  STENCIL ZERO MISMATCH at (%u,%u): got 0x%02X, expected 0x00\n", x, y, got);
                        zeroOk = false;
                        break;
                    }
                }
            }
        }
        CHECK(zeroOk, "Depth24PlusStencil8 StencilOnly lazy zero-init reads 16x 0x00");

        // D2: direct (offset=0) and staged (offset=4) copyBufferToTexture on StencilOnly + readback.
        auto verifyStencilUpload = [&](uint64_t uploadOffset, uint8_t baseVal, const char *checkMsg)
        {
            std::vector<uint8_t> uploadData(static_cast<size_t>(kUploadSize), 0u);
            for (uint32_t y = 0; y < kDim; ++y)
            {
                for (uint32_t x = 0; x < kDim; ++x)
                {
                    uploadData[static_cast<size_t>(uploadOffset) + static_cast<size_t>(y) * kBytesPerRow + x] =
                        static_cast<uint8_t>(baseVal + y * 16u + x);
                }
            }
            wgpuQueueWriteBuffer(queue, uploadBuf, 0, uploadData.data(), uploadData.size());

            std::vector<uint8_t> actual;
            const bool mapped = ReadbackStencilMip(instance,
                                                   device,
                                                   queue,
                                                   dsTex,
                                                   sentinelBuf,
                                                   readBuf,
                                                   kDim,
                                                   kBytesPerRow,
                                                   uploadBuf,
                                                   uploadOffset,
                                                   actual);

            bool matched = mapped;
            if (mapped)
            {
                for (uint32_t y = 0; y < kDim && matched; ++y)
                {
                    for (uint32_t x = 0; x < kDim; ++x)
                    {
                        const uint8_t got = actual[static_cast<size_t>(y) * kBytesPerRow + x];
                        const uint8_t exp = static_cast<uint8_t>(baseVal + y * 16u + x);
                        if (got != exp)
                        {
                            fprintf(stderr,
                                    "  STENCIL B2T (offset=%llu) MISMATCH at (%u,%u): got 0x%02X, expected 0x%02X\n",
                                    static_cast<unsigned long long>(uploadOffset), x, y, got, exp);
                            matched = false;
                            break;
                        }
                    }
                }
            }
            CHECK(matched, checkMsg);
        };

        verifyStencilUpload(0, 0x50u, "Depth24PlusStencil8 direct copyBufferToTexture (offset=0) round-trips 16 stencil bytes");
        verifyStencilUpload(kStagedOffset,
                            0x10u,
                            "Depth24PlusStencil8 staged copyBufferToTexture (offset=4) round-trips 16 stencil bytes");
    }

    if (uploadBuf)
        wgpuBufferRelease(uploadBuf);
    if (readBuf)
        wgpuBufferRelease(readBuf);
    if (sentinelBuf)
        wgpuBufferRelease(sentinelBuf);
    if (dsTex)
        wgpuTextureRelease(dsTex);
}

static void RunDepthStencilLazyZeroAndCopyTest(WGPUInstance instance, WGPUDevice device, WGPUQueue queue)
{
    printf("\n--- 23. Non-RenderAttachment Depth/Stencil Lazy Zero-Init & Copies ---\n");

    RunDepth32CopySubtests(instance, device, queue);
    RunStencilCopySubtest(instance, device, queue);
}

static bool RequestFeatureDevice(WGPUInstance instance,
                                 WGPUFeatureName feature,
                                 WGPUAdapter &outAdapter,
                                 WGPUDevice &outDevice,
                                 WGPUQueue &outQueue)
{
    outAdapter = nullptr;
    outDevice = nullptr;
    outQueue = nullptr;

    WGPURequestAdapterCallbackInfo adapterCb{};
    adapterCb.mode = WGPUCallbackMode_AllowSpontaneous;
    adapterCb.callback = [](WGPURequestAdapterStatus status,
                            WGPUAdapter a,
                            WGPUStringView msg,
                            void *u1,
                            void *u2)
    {
        (void)msg;
        (void)u2;
        *static_cast<WGPUAdapter *>(u1) = (status == WGPURequestAdapterStatus_Success) ? a : nullptr;
    };
    adapterCb.userdata1 = &outAdapter;
    wgpuInstanceRequestAdapter(instance, nullptr, adapterCb);
    if (!outAdapter)
        return false;

    WGPUUncapturedErrorCallbackInfo errCb{};
    errCb.callback = uncapturedError;

    WGPUDeviceDescriptor devDesc{};
    devDesc.label = sv("feature_test_device");
    devDesc.requiredFeatureCount = 1;
    devDesc.requiredFeatures = &feature;
    devDesc.uncapturedErrorCallbackInfo = errCb;

    WGPURequestDeviceCallbackInfo devCb{};
    devCb.mode = WGPUCallbackMode_AllowSpontaneous;
    devCb.callback = [](WGPURequestDeviceStatus status,
                        WGPUDevice d,
                        WGPUStringView msg,
                        void *u1,
                        void *u2)
    {
        (void)msg;
        (void)u2;
        *static_cast<WGPUDevice *>(u1) = (status == WGPURequestDeviceStatus_Success) ? d : nullptr;
    };
    devCb.userdata1 = &outDevice;
    wgpuAdapterRequestDevice(outAdapter, &devDesc, devCb);
    if (!outDevice)
    {
        wgpuAdapterRelease(outAdapter);
        outAdapter = nullptr;
        return false;
    }

    outQueue = wgpuDeviceGetQueue(outDevice);
    return outQueue != nullptr;
}

static WGPUErrorType PopValidationError(WGPUDevice device)
{
    WGPUErrorType captured = WGPUErrorType_NoError;
    WGPUPopErrorScopeCallbackInfo popCb{};
    popCb.mode = WGPUCallbackMode_AllowSpontaneous;
    popCb.callback = [](WGPUPopErrorScopeStatus status,
                        WGPUErrorType type,
                        WGPUStringView msg,
                        void *u1,
                        void *u2)
    {
        (void)msg;
        (void)u2;
        if (status == WGPUPopErrorScopeStatus_Success)
            *static_cast<WGPUErrorType *>(u1) = type;
    };
    popCb.userdata1 = &captured;
    wgpuDevicePopErrorScope(device, popCb);
    return captured;
}

static void CheckSubgroupSizeValidationRejection(WGPUDevice device,
                                                 const char *label,
                                                 const std::string &wgsl,
                                                 const char *checkMsg)
{
    wgpuDevicePushErrorScope(device, WGPUErrorFilter_Validation);

    WGPUShaderModule shader = CreateWgslShader(device, label, wgsl.c_str());
    WGPUComputePipelineDescriptor cpDesc{};
    cpDesc.label = sv(label);
    cpDesc.layout = nullptr;
    cpDesc.compute.module = shader;
    cpDesc.compute.entryPoint = sv("main");

    WGPUComputePipeline pipe = shader ? wgpuDeviceCreateComputePipeline(device, &cpDesc) : nullptr;
    const WGPUErrorType err = PopValidationError(device);
    CHECK(err == WGPUErrorType_Validation, checkMsg);

    if (pipe)
        wgpuComputePipelineRelease(pipe);
    if (shader)
        wgpuShaderModuleRelease(shader);
}

static void RunSubgroupSizeControlSubtest(WGPUInstance instance, WGPUAdapter adapter)
{
    if (wgpuAdapterHasFeature(adapter, WGPUFeatureName_SubgroupSizeControl) != WGPU_TRUE)
    {
        printf("  SKIP: adapter does not advertise subgroup-size-control\n");
        return;
    }

    WGPUAdapterInfo info{};
    wgpuAdapterGetInfo(adapter, &info);
    const uint32_t minSz = info.subgroupMinSize;
    wgpuAdapterInfoFreeMembers(info);

    WGPUAdapter sscAdapter = nullptr;
    WGPUDevice sscDev = nullptr;
    WGPUQueue sscQueue = nullptr;
    const bool created = RequestFeatureDevice(
        instance, WGPUFeatureName_SubgroupSizeControl, sscAdapter, sscDev, sscQueue);
    CHECK(created, "device created with subgroup-size-control only");
    if (!created)
        return;

    CHECK(wgpuDeviceHasFeature(sscDev, WGPUFeatureName_SubgroupSizeControl) == WGPU_TRUE,
          "device reports subgroup-size-control feature");
    CHECK(wgpuDeviceHasFeature(sscDev, WGPUFeatureName_Subgroups) == WGPU_TRUE,
          "subgroup-size-control implies subgroups on device");

    const std::string wgsl =
        "enable subgroup_size_control;\n"
        "@group(0) @binding(0) var<storage, read_write> out_buf: array<u32>;\n"
        "@compute @workgroup_size(" +
        std::to_string(minSz) + ") @subgroup_size(" + std::to_string(minSz) +
        ")\n"
        "fn main(@builtin(subgroup_size) s: u32, @builtin(local_invocation_index) lid: u32) {\n"
        "    if (lid == 0u) {\n"
        "        out_buf[0] = s;\n"
        "    }\n"
        "}\n";

    WGPUShaderModule shader = CreateWgslShader(sscDev, "ssc_shader", wgsl.c_str());
    CHECK(shader != nullptr, "subgroup-size-control shader module created");

    WGPUComputePipelineDescriptor cpDesc{};
    cpDesc.label = sv("ssc_pipeline");
    cpDesc.layout = nullptr;
    cpDesc.compute.module = shader;
    cpDesc.compute.entryPoint = sv("main");
    WGPUComputePipeline pipe = shader ? wgpuDeviceCreateComputePipeline(sscDev, &cpDesc) : nullptr;
    CHECK(pipe != nullptr, "subgroup-size-control compute pipeline created");

    WGPUBufferDescriptor storageDesc{};
    storageDesc.label = sv("ssc_out");
    storageDesc.size = 16;
    storageDesc.usage = WGPUBufferUsage_Storage | WGPUBufferUsage_CopySrc;
    WGPUBuffer storageBuf = wgpuDeviceCreateBuffer(sscDev, &storageDesc);

    WGPUBufferDescriptor readDesc{};
    readDesc.label = sv("ssc_readback");
    readDesc.size = 16;
    readDesc.usage = WGPUBufferUsage_MapRead | WGPUBufferUsage_CopyDst;
    WGPUBuffer readBuf = wgpuDeviceCreateBuffer(sscDev, &readDesc);

    WGPUBindGroupLayout bgl = pipe ? wgpuComputePipelineGetBindGroupLayout(pipe, 0) : nullptr;
    WGPUBindGroupEntry bgEntry{};
    bgEntry.binding = 0;
    bgEntry.buffer = storageBuf;
    bgEntry.offset = 0;
    bgEntry.size = 16;

    WGPUBindGroupDescriptor bgDesc{};
    bgDesc.label = sv("ssc_bg");
    bgDesc.layout = bgl;
    bgDesc.entryCount = 1;
    bgDesc.entries = &bgEntry;
    WGPUBindGroup bg = (bgl && storageBuf) ? wgpuDeviceCreateBindGroup(sscDev, &bgDesc) : nullptr;

    if (pipe && bg && storageBuf && readBuf)
    {
        WGPUCommandEncoder enc = wgpuDeviceCreateCommandEncoder(sscDev, nullptr);
        WGPUComputePassEncoder pass = enc ? wgpuCommandEncoderBeginComputePass(enc, nullptr) : nullptr;
        if (pass)
        {
            wgpuComputePassEncoderSetPipeline(pass, pipe);
            wgpuComputePassEncoderSetBindGroup(pass, 0, bg, 0, nullptr);
            wgpuComputePassEncoderDispatchWorkgroups(pass, 1, 1, 1);
            wgpuComputePassEncoderEnd(pass);
            wgpuComputePassEncoderRelease(pass);
        }
        if (enc)
        {
            wgpuCommandEncoderCopyBufferToBuffer(enc, storageBuf, 0, readBuf, 0, 16);
            WGPUCommandBuffer cmd = wgpuCommandEncoderFinish(enc, nullptr);
            if (cmd)
            {
                wgpuQueueSubmit(sscQueue, 1, &cmd);
                wgpuCommandBufferRelease(cmd);
            }
            wgpuCommandEncoderRelease(enc);
        }

        uint32_t result[4] = {};
        const bool mapped = ReadbackBuffer(instance, readBuf, result, sizeof(result));
        CHECK(mapped, "subgroup-size-control readback mapped");
        if (mapped)
            CHECK(result[0] == minSz, "subgroup-size-control shader observed requested subgroup_size");
    }

    const uint32_t outOfRangeSz = minSz / 2u;
    const std::string outOfRangeWgsl =
        "enable subgroup_size_control;\n"
        "@compute @workgroup_size(" +
        std::to_string(minSz) + ") @subgroup_size(" + std::to_string(outOfRangeSz) +
        ")\nfn main() {}\n";
    CheckSubgroupSizeValidationRejection(
        sscDev,
        "ssc_out_of_range",
        outOfRangeWgsl,
        "out-of-range @subgroup_size triggers validation error");

    const std::string nonMultipleWgsl =
        "enable subgroup_size_control;\n"
        "@compute @workgroup_size(" +
        std::to_string(minSz + 1u) + ") @subgroup_size(" + std::to_string(minSz) +
        ")\nfn main() {}\n";
    CheckSubgroupSizeValidationRejection(
        sscDev,
        "ssc_non_multiple",
        nonMultipleWgsl,
        "non-multiple workgroup_size.x for @subgroup_size triggers validation error");

    if (bg)
        wgpuBindGroupRelease(bg);
    if (bgl)
        wgpuBindGroupLayoutRelease(bgl);
    if (readBuf)
        wgpuBufferRelease(readBuf);
    if (storageBuf)
        wgpuBufferRelease(storageBuf);
    if (pipe)
        wgpuComputePipelineRelease(pipe);
    if (shader)
        wgpuShaderModuleRelease(shader);

    wgpuDeviceDestroy(sscDev);
    wgpuQueueRelease(sscQueue);
    wgpuDeviceRelease(sscDev);
    wgpuAdapterRelease(sscAdapter);
}

static void RunSnorm10_10_10_2VertexSubtest(WGPUInstance instance, WGPUDevice device, WGPUQueue queue)
{
    const char *wgsl = R"(
struct VsOut {
    @builtin(position) pos: vec4f,
    @location(0) @interpolate(flat) color: vec4f,
};

@vertex fn vs_main(@builtin(vertex_index) vid: u32, @location(0) v: vec4f) -> VsOut {
    var positions = array<vec2f, 3>(
        vec2f(-1.0, -1.0),
        vec2f(3.0, -1.0),
        vec2f(-1.0, 3.0),
    );
    var out: VsOut;
    out.pos = vec4f(positions[vid], 0.0, 1.0);
    out.color = v;
    return out;
}

@fragment fn fs_main(in: VsOut) -> @location(0) vec4f {
    return in.color;
}
)";

    constexpr uint32_t kDim = 4;
    constexpr uint32_t kBytesPerRow = 256;
    constexpr uint64_t kReadbackSize = kBytesPerRow * kDim;
    // Packed snorm10-10-10-2: x=-512 (0x200 -> -1.0), y=0 (0.0), z=+511 (0x1FF -> +1.0), w=-2 (0b10 -> -1.0).
    constexpr uint32_t kPackedSnorm10 = (0x2u << 30) | (0x1FFu << 20) | (0u << 10) | 0x200u;
    const uint32_t vertexData[4] = {kPackedSnorm10, kPackedSnorm10, kPackedSnorm10, 0u};

    WGPUBufferDescriptor vbDesc{};
    vbDesc.label = sv("snorm10_vb");
    vbDesc.size = sizeof(vertexData);
    vbDesc.usage = WGPUBufferUsage_Vertex | WGPUBufferUsage_CopyDst;
    WGPUBuffer vb = wgpuDeviceCreateBuffer(device, &vbDesc);
    if (vb)
        wgpuQueueWriteBuffer(queue, vb, 0, vertexData, sizeof(vertexData));

    WGPUTextureDescriptor rtDesc{};
    rtDesc.label = sv("snorm10_rt");
    rtDesc.usage = WGPUTextureUsage_RenderAttachment | WGPUTextureUsage_CopySrc;
    rtDesc.dimension = WGPUTextureDimension_2D;
    rtDesc.size = {kDim, kDim, 1};
    rtDesc.format = WGPUTextureFormat_RGBA32Float;
    rtDesc.mipLevelCount = 1;
    rtDesc.sampleCount = 1;
    WGPUTexture rtTex = wgpuDeviceCreateTexture(device, &rtDesc);
    WGPUTextureView rtView = rtTex ? wgpuTextureCreateView(rtTex, nullptr) : nullptr;

    WGPUBufferDescriptor readDesc{};
    readDesc.label = sv("snorm10_readback");
    readDesc.size = kReadbackSize;
    readDesc.usage = WGPUBufferUsage_MapRead | WGPUBufferUsage_CopyDst;
    WGPUBuffer readBuf = wgpuDeviceCreateBuffer(device, &readDesc);

    WGPUShaderModule shader = CreateWgslShader(device, "snorm10_shader", wgsl);

    WGPUVertexAttribute attr{};
    attr.format = WGPUVertexFormat_Snorm10_10_10_2;
    attr.offset = 0;
    attr.shaderLocation = 0;

    WGPUVertexBufferLayout vbLayout{};
    vbLayout.stepMode = WGPUVertexStepMode_Vertex;
    vbLayout.arrayStride = sizeof(uint32_t);
    vbLayout.attributeCount = 1;
    vbLayout.attributes = &attr;

    WGPUColorTargetState colorTarget{};
    colorTarget.format = WGPUTextureFormat_RGBA32Float;
    colorTarget.writeMask = WGPUColorWriteMask_All;

    WGPUFragmentState fragState{};
    fragState.module = shader;
    fragState.entryPoint = sv("fs_main");
    fragState.targetCount = 1;
    fragState.targets = &colorTarget;

    WGPURenderPipelineDescriptor rpDesc{};
    rpDesc.label = sv("snorm10_pipeline");
    rpDesc.layout = nullptr;
    rpDesc.vertex.module = shader;
    rpDesc.vertex.entryPoint = sv("vs_main");
    rpDesc.vertex.bufferCount = 1;
    rpDesc.vertex.buffers = &vbLayout;
    rpDesc.primitive.topology = WGPUPrimitiveTopology_TriangleList;
    rpDesc.primitive.frontFace = WGPUFrontFace_CCW;
    rpDesc.primitive.cullMode = WGPUCullMode_None;
    rpDesc.multisample.count = 1;
    rpDesc.multisample.mask = 0xFFFFFFFFu;
    rpDesc.fragment = &fragState;

    WGPURenderPipeline pipe = shader ? wgpuDeviceCreateRenderPipeline(device, &rpDesc) : nullptr;
    CHECK(pipe != nullptr, "snorm10-10-10-2 render pipeline created");

    if (pipe && vb && rtTex && rtView && readBuf)
    {
        WGPUCommandEncoder enc = wgpuDeviceCreateCommandEncoder(device, nullptr);
        WGPURenderPassColorAttachment colorAtt{};
        colorAtt.view = rtView;
        colorAtt.depthSlice = WGPU_DEPTH_SLICE_UNDEFINED;
        colorAtt.loadOp = WGPULoadOp_Clear;
        colorAtt.storeOp = WGPUStoreOp_Store;
        colorAtt.clearValue = {0.0, 0.0, 0.0, 0.0};

        WGPURenderPassDescriptor passDesc{};
        passDesc.colorAttachmentCount = 1;
        passDesc.colorAttachments = &colorAtt;

        WGPURenderPassEncoder pass = enc ? wgpuCommandEncoderBeginRenderPass(enc, &passDesc) : nullptr;
        if (pass)
        {
            wgpuRenderPassEncoderSetPipeline(pass, pipe);
            wgpuRenderPassEncoderSetVertexBuffer(pass, 0, vb, 0, sizeof(vertexData));
            wgpuRenderPassEncoderDraw(pass, 3, 1, 0, 0);
            wgpuRenderPassEncoderEnd(pass);
            wgpuRenderPassEncoderRelease(pass);
        }

        if (enc)
        {
            WGPUTexelCopyTextureInfo srcInfo{};
            srcInfo.texture = rtTex;
            srcInfo.mipLevel = 0;
            srcInfo.origin = {0, 0, 0};
            srcInfo.aspect = WGPUTextureAspect_All;

            WGPUTexelCopyBufferInfo dstInfo{};
            dstInfo.buffer = readBuf;
            dstInfo.layout.offset = 0;
            dstInfo.layout.bytesPerRow = kBytesPerRow;
            dstInfo.layout.rowsPerImage = kDim;

            WGPUExtent3D copyExtent{kDim, kDim, 1};
            wgpuCommandEncoderCopyTextureToBuffer(enc, &srcInfo, &dstInfo, &copyExtent);

            WGPUCommandBuffer cmd = wgpuCommandEncoderFinish(enc, nullptr);
            if (cmd)
            {
                wgpuQueueSubmit(queue, 1, &cmd);
                wgpuCommandBufferRelease(cmd);
            }
            wgpuCommandEncoderRelease(enc);
        }

        std::vector<uint8_t> bytes(kReadbackSize, 0u);
        const bool mapped = ReadbackBuffer(instance, readBuf, bytes.data(), bytes.size());
        CHECK(mapped, "snorm10-10-10-2 render target readback mapped");
        if (mapped)
        {
            float got[4] = {};
            std::memcpy(got, bytes.data(), sizeof(got));
            const bool match =
                std::fabs(got[0] - (-1.0f)) < 1e-4f &&
                std::fabs(got[1] - 0.0f) < 1e-4f &&
                std::fabs(got[2] - 1.0f) < 1e-4f &&
                std::fabs(got[3] - (-1.0f)) < 1e-4f;
            if (!match)
            {
                fprintf(stderr,
                        "  SNORM10 MISMATCH: got (%.6f, %.6f, %.6f, %.6f), expected (-1.0, 0.0, 1.0, -1.0)\n",
                        got[0], got[1], got[2], got[3]);
            }
            CHECK(match, "snorm10-10-10-2 unpacks (-512, 0, +511, -2) to (-1, 0, +1, -1)");
        }
    }

    if (pipe)
        wgpuRenderPipelineRelease(pipe);
    if (shader)
        wgpuShaderModuleRelease(shader);
    if (readBuf)
        wgpuBufferRelease(readBuf);
    if (rtView)
        wgpuTextureViewRelease(rtView);
    if (rtTex)
        wgpuTextureRelease(rtTex);
    if (vb)
        wgpuBufferRelease(vb);
}

static void RunAtomicVec2uMinMaxSubtest(WGPUInstance instance, WGPUAdapter adapter)
{
    if (wgpuAdapterHasFeature(adapter, WGPUFeatureName_AtomicVec2uMinMax) != WGPU_TRUE)
    {
        printf("  SKIP: adapter does not advertise atomic-vec2u-min-max\n");
        return;
    }

    WGPUAdapter a64Adapter = nullptr;
    WGPUDevice a64Dev = nullptr;
    WGPUQueue a64Queue = nullptr;
    const bool created = RequestFeatureDevice(
        instance, WGPUFeatureName_AtomicVec2uMinMax, a64Adapter, a64Dev, a64Queue);
    CHECK(created, "device created with atomic-vec2u-min-max");
    if (!created)
        return;

    const char *wgsl = R"(
enable atomic_vec2u_min_max;

struct Out {
    min_val: atomic<vec2u>,
    max_val: atomic<vec2u>,
};

@group(0) @binding(0) var<storage, read_write> out_buf: Out;

@compute @workgroup_size(4)
fn main(@builtin(local_invocation_index) lid: u32) {
    var vals = array<vec2u, 4>(
        vec2u(0x00000100u, 0x00000002u),
        vec2u(0xFFFFFF00u, 0x00000001u),
        vec2u(0x00000005u, 0x00000003u),
        vec2u(0x00000200u, 0x00000002u),
    );
    let v = vals[lid];
    atomicStoreMin(&out_buf.min_val, v);
    atomicStoreMax(&out_buf.max_val, v);
}
)";

    WGPUShaderModule shader = CreateWgslShader(a64Dev, "atomic_vec2u_shader", wgsl);
    CHECK(shader != nullptr, "atomic-vec2u-min-max shader module created");

    WGPUComputePipelineDescriptor cpDesc{};
    cpDesc.label = sv("atomic_vec2u_pipeline");
    cpDesc.layout = nullptr;
    cpDesc.compute.module = shader;
    cpDesc.compute.entryPoint = sv("main");
    WGPUComputePipeline pipe = shader ? wgpuDeviceCreateComputePipeline(a64Dev, &cpDesc) : nullptr;
    CHECK(pipe != nullptr, "atomic-vec2u-min-max compute pipeline created");

    WGPUBufferDescriptor storageDesc{};
    storageDesc.label = sv("atomic_vec2u_out");
    storageDesc.size = 16;
    storageDesc.usage = WGPUBufferUsage_Storage | WGPUBufferUsage_CopySrc | WGPUBufferUsage_CopyDst;
    WGPUBuffer storageBuf = wgpuDeviceCreateBuffer(a64Dev, &storageDesc);

    const uint32_t initData[4] = {0xFFFFFFFFu, 0xFFFFFFFFu, 0u, 0u};
    if (storageBuf)
        wgpuQueueWriteBuffer(a64Queue, storageBuf, 0, initData, sizeof(initData));

    WGPUBufferDescriptor readDesc{};
    readDesc.label = sv("atomic_vec2u_readback");
    readDesc.size = 16;
    readDesc.usage = WGPUBufferUsage_MapRead | WGPUBufferUsage_CopyDst;
    WGPUBuffer readBuf = wgpuDeviceCreateBuffer(a64Dev, &readDesc);

    WGPUBindGroupLayout bgl = pipe ? wgpuComputePipelineGetBindGroupLayout(pipe, 0) : nullptr;
    WGPUBindGroupEntry bgEntry{};
    bgEntry.binding = 0;
    bgEntry.buffer = storageBuf;
    bgEntry.offset = 0;
    bgEntry.size = 16;

    WGPUBindGroupDescriptor bgDesc{};
    bgDesc.label = sv("atomic_vec2u_bg");
    bgDesc.layout = bgl;
    bgDesc.entryCount = 1;
    bgDesc.entries = &bgEntry;
    WGPUBindGroup bg = (bgl && storageBuf) ? wgpuDeviceCreateBindGroup(a64Dev, &bgDesc) : nullptr;

    if (pipe && bg && storageBuf && readBuf)
    {
        WGPUCommandEncoder enc = wgpuDeviceCreateCommandEncoder(a64Dev, nullptr);
        WGPUComputePassEncoder pass = enc ? wgpuCommandEncoderBeginComputePass(enc, nullptr) : nullptr;
        if (pass)
        {
            wgpuComputePassEncoderSetPipeline(pass, pipe);
            wgpuComputePassEncoderSetBindGroup(pass, 0, bg, 0, nullptr);
            wgpuComputePassEncoderDispatchWorkgroups(pass, 1, 1, 1);
            wgpuComputePassEncoderEnd(pass);
            wgpuComputePassEncoderRelease(pass);
        }
        if (enc)
        {
            wgpuCommandEncoderCopyBufferToBuffer(enc, storageBuf, 0, readBuf, 0, 16);
            WGPUCommandBuffer cmd = wgpuCommandEncoderFinish(enc, nullptr);
            if (cmd)
            {
                wgpuQueueSubmit(a64Queue, 1, &cmd);
                wgpuCommandBufferRelease(cmd);
            }
            wgpuCommandEncoderRelease(enc);
        }

        uint32_t got[4] = {};
        const bool mapped = ReadbackBuffer(instance, readBuf, got, sizeof(got));
        CHECK(mapped, "atomic-vec2u-min-max readback mapped");
        if (mapped)
        {
            const bool minOk = got[0] == 0xFFFFFF00u && got[1] == 0x00000001u;
            const bool maxOk = got[2] == 0x00000005u && got[3] == 0x00000003u;
            if (!minOk || !maxOk)
            {
                fprintf(stderr,
                        "  ATOMIC_VEC2U MISMATCH: min=(0x%08X,0x%08X) max=(0x%08X,0x%08X)\n",
                        got[0], got[1], got[2], got[3]);
            }
            CHECK(minOk, "atomicStoreMin computes exact 64-bit min vec2u");
            CHECK(maxOk, "atomicStoreMax computes exact 64-bit max vec2u");
        }
    }

    if (bg)
        wgpuBindGroupRelease(bg);
    if (bgl)
        wgpuBindGroupLayoutRelease(bgl);
    if (readBuf)
        wgpuBufferRelease(readBuf);
    if (storageBuf)
        wgpuBufferRelease(storageBuf);
    if (pipe)
        wgpuComputePipelineRelease(pipe);
    if (shader)
        wgpuShaderModuleRelease(shader);

    wgpuDeviceDestroy(a64Dev);
    wgpuQueueRelease(a64Queue);
    wgpuDeviceRelease(a64Dev);
    wgpuAdapterRelease(a64Adapter);
}

static void RunSubgroupSnorm10AtomicVec2uTests(WGPUInstance instance,
                                               WGPUAdapter adapter,
                                               WGPUDevice device,
                                               WGPUQueue queue)
{
    printf("\n--- 24. Subgroup Size Control, snorm10-10-10-2 Vertex & atomic-vec2u-min-max ---\n");

    // Verify comment-obfuscated `enable` directives do not bypass device feature gating.
    {
        wgpuDevicePushErrorScope(device, WGPUErrorFilter_Validation);

        const char *commentedEnableWgsl =
            "enable /* comment */ subgroup_size_control;\n"
            "@compute @workgroup_size(32) @subgroup_size(32)\n"
            "fn main() {}\n";
        WGPUShaderSourceWGSL wgslSrc{};
        wgslSrc.chain.sType = WGPUSType_ShaderSourceWGSL;
        wgslSrc.code = {commentedEnableWgsl, WGPU_STRLEN};
        WGPUShaderModuleDescriptor smDesc{};
        smDesc.label = {"ssc_comment_bypass_check", WGPU_STRLEN};
        smDesc.nextInChain = &wgslSrc.chain;
        WGPUShaderModule sm = wgpuDeviceCreateShaderModule(device, &smDesc);

        struct ScopeState
        {
            bool done = false;
            WGPUErrorType type = WGPUErrorType_NoError;
        } scopeState;
        WGPUPopErrorScopeCallbackInfo popCb{};
        popCb.mode = WGPUCallbackMode_AllowSpontaneous;
        popCb.callback = [](WGPUPopErrorScopeStatus, WGPUErrorType type, WGPUStringView, void *u1, void *)
        {
            auto *s = static_cast<ScopeState *>(u1);
            s->type = type;
            s->done = true;
        };
        popCb.userdata1 = &scopeState;
        wgpuDevicePopErrorScope(device, popCb);
        CHECK(scopeState.done && scopeState.type == WGPUErrorType_Validation,
              "comment-obfuscated enable subgroup_size_control rejected without device feature");

        if (sm)
            wgpuShaderModuleRelease(sm);
    }

    RunSubgroupSizeControlSubtest(instance, adapter);
    RunSnorm10_10_10_2VertexSubtest(instance, device, queue);
    RunAtomicVec2uMinMaxSubtest(instance, adapter);
}

static bool SubmitComputeAndReadback(WGPUInstance instance,
                                     WGPUDevice device,
                                     WGPUQueue queue,
                                     WGPUComputePipeline pipeline,
                                     WGPUBindGroup bindGroup,
                                     WGPUBuffer storageBuf,
                                     WGPUBuffer readBuf,
                                     void *outData,
                                     size_t size)
{
    WGPUCommandEncoder enc = wgpuDeviceCreateCommandEncoder(device, nullptr);
    WGPUComputePassEncoder pass = enc ? wgpuCommandEncoderBeginComputePass(enc, nullptr) : nullptr;
    if (pass)
    {
        wgpuComputePassEncoderSetPipeline(pass, pipeline);
        wgpuComputePassEncoderSetBindGroup(pass, 0, bindGroup, 0, nullptr);
        wgpuComputePassEncoderDispatchWorkgroups(pass, 1, 1, 1);
        wgpuComputePassEncoderEnd(pass);
        wgpuComputePassEncoderRelease(pass);
    }

    bool mapped = false;
    if (enc)
    {
        wgpuCommandEncoderCopyBufferToBuffer(enc, storageBuf, 0, readBuf, 0, size);
        WGPUCommandBuffer cmd = wgpuCommandEncoderFinish(enc, nullptr);
        if (cmd)
        {
            wgpuQueueSubmit(queue, 1, &cmd);
            wgpuCommandBufferRelease(cmd);
            mapped = ReadbackBuffer(instance, readBuf, outData, size);
        }

        wgpuCommandEncoderRelease(enc);
    }

    return mapped;
}

static bool ReadbackTexture4x4(WGPUInstance instance,
                               WGPUDevice device,
                               WGPUQueue queue,
                               WGPUTexture texture,
                               WGPUTextureAspect aspect,
                               WGPUBuffer readBuf,
                               uint32_t bytesPerRow,
                               std::vector<uint8_t> &outBytes)
{
    constexpr uint32_t kDim = 4;
    const uint64_t readSize = static_cast<uint64_t>(kDim) * bytesPerRow;

    WGPUCommandEncoder enc = wgpuDeviceCreateCommandEncoder(device, nullptr);
    if (!enc)
        return false;

    WGPUTexelCopyTextureInfo srcInfo{};
    srcInfo.texture = texture;
    srcInfo.mipLevel = 0;
    srcInfo.origin = {0, 0, 0};
    srcInfo.aspect = aspect;

    WGPUTexelCopyBufferInfo dstInfo{};
    dstInfo.buffer = readBuf;
    dstInfo.layout.offset = 0;
    dstInfo.layout.bytesPerRow = bytesPerRow;
    dstInfo.layout.rowsPerImage = kDim;

    const WGPUExtent3D extent{kDim, kDim, 1};
    wgpuCommandEncoderCopyTextureToBuffer(enc, &srcInfo, &dstInfo, &extent);

    WGPUCommandBuffer cmd = wgpuCommandEncoderFinish(enc, nullptr);
    wgpuCommandEncoderRelease(enc);
    if (!cmd)
        return false;

    wgpuQueueSubmit(queue, 1, &cmd);
    wgpuCommandBufferRelease(cmd);

    outBytes.assign(static_cast<size_t>(readSize), 0u);
    return ReadbackBuffer(instance, readBuf, outBytes.data(), outBytes.size());
}

static void RunExternalTextureTest(WGPUInstance instance, WGPUDevice device, WGPUQueue queue)
{
    printf("\n--- 25. ExternalTexture Lifecycle & Sampling ---\n");

    WGPUTextureDescriptor texDesc{};
    texDesc.label = sv("smoke_ext_backing_tex");
    texDesc.usage = WGPUTextureUsage_TextureBinding | WGPUTextureUsage_CopyDst;
    texDesc.dimension = WGPUTextureDimension_2D;
    texDesc.size = {2, 2, 1};
    texDesc.format = WGPUTextureFormat_RGBA8Unorm;
    texDesc.mipLevelCount = 1;
    texDesc.sampleCount = 1;
    WGPUTexture tex = wgpuDeviceCreateTexture(device, &texDesc);
    CHECK(tex != nullptr, "external texture backing RGBA8Unorm texture created");

    const uint8_t pixels[16] = {
        0x11u,
        0x22u,
        0x33u,
        0xFFu,
        0x11u,
        0x22u,
        0x33u,
        0xFFu,
        0x11u,
        0x22u,
        0x33u,
        0xFFu,
        0x11u,
        0x22u,
        0x33u,
        0xFFu,
    };
    if (tex)
    {
        WGPUTexelCopyTextureInfo dst{};
        dst.texture = tex;
        dst.mipLevel = 0;
        dst.origin = {0, 0, 0};
        dst.aspect = WGPUTextureAspect_All;

        WGPUTexelCopyBufferLayout layout{};
        layout.offset = 0;
        layout.bytesPerRow = 8;
        layout.rowsPerImage = 2;

        const WGPUExtent3D writeExtent{2, 2, 1};
        wgpuQueueWriteTexture(queue, &dst, pixels, sizeof(pixels), &layout, &writeExtent);
    }

    WGPUTextureViewDescriptor viewDesc{};
    viewDesc.label = sv("smoke_ext_backing_view");
    viewDesc.format = WGPUTextureFormat_RGBA8Unorm;
    viewDesc.dimension = WGPUTextureViewDimension_2D;
    viewDesc.aspect = WGPUTextureAspect_All;
    viewDesc.baseMipLevel = 0;
    viewDesc.mipLevelCount = 1;
    viewDesc.baseArrayLayer = 0;
    viewDesc.arrayLayerCount = 1;
    viewDesc.usage = WGPUTextureUsage_TextureBinding;
    WGPUTextureView view = tex ? wgpuTextureCreateView(tex, &viewDesc) : nullptr;
    CHECK(view != nullptr, "external texture backing 2D view created");

    WGPUExternalTexture extTex =
        view ? wgpuPhasmaDeviceImportExternalTexture(device, view, sv("smoke_ext_tex")) : nullptr;
    CHECK(extTex != nullptr, "wgpuPhasmaDeviceImportExternalTexture returns non-null");

    if (extTex)
    {
        wgpuExternalTextureSetLabel(extTex, sv("smoke_ext_tex_renamed"));
        wgpuExternalTextureAddRef(extTex);
        wgpuExternalTextureRelease(extTex);
    }

    const char *wgsl = R"(
@group(0) @binding(0) var extTex: texture_external;
@group(0) @binding(1) var<storage, read_write> outBuf: array<f32, 4>;

@compute @workgroup_size(1)
fn main() {
    let px = textureLoad(extTex, vec2u(0u, 0u));
    outBuf[0] = px.r;
    outBuf[1] = px.g;
    outBuf[2] = px.b;
    outBuf[3] = px.a;
}
)";

    WGPUShaderModule shader = CreateWgslShader(device, "smoke_ext_shader", wgsl);
    CHECK(shader != nullptr, "external texture compute shader created");

    WGPUExternalTextureBindingLayout extLayout{};
    extLayout.chain.sType = WGPUSType_ExternalTextureBindingLayout;

    WGPUBindGroupLayoutEntry bglEntries[2] = {};
    bglEntries[0].nextInChain = &extLayout.chain;
    bglEntries[0].binding = 0;
    bglEntries[0].visibility = WGPUShaderStage_Compute;

    bglEntries[1].binding = 1;
    bglEntries[1].visibility = WGPUShaderStage_Compute;
    bglEntries[1].buffer.type = WGPUBufferBindingType_Storage;
    bglEntries[1].buffer.minBindingSize = sizeof(float) * 4;

    WGPUBindGroupLayoutDescriptor bglDesc{};
    bglDesc.label = sv("smoke_ext_bgl");
    bglDesc.entryCount = 2;
    bglDesc.entries = bglEntries;
    WGPUBindGroupLayout bgl = wgpuDeviceCreateBindGroupLayout(device, &bglDesc);
    CHECK(bgl != nullptr, "external texture bind group layout created");

    WGPUPipelineLayoutDescriptor plDesc{};
    plDesc.label = sv("smoke_ext_pl");
    plDesc.bindGroupLayoutCount = 1;
    plDesc.bindGroupLayouts = &bgl;
    WGPUPipelineLayout pl = bgl ? wgpuDeviceCreatePipelineLayout(device, &plDesc) : nullptr;

    WGPUComputePipelineDescriptor cpDesc{};
    cpDesc.label = sv("smoke_ext_pipeline");
    cpDesc.layout = pl;
    cpDesc.compute.module = shader;
    cpDesc.compute.entryPoint = sv("main");
    WGPUComputePipeline pipeline =
        (shader && pl) ? wgpuDeviceCreateComputePipeline(device, &cpDesc) : nullptr;
    CHECK(pipeline != nullptr, "external texture compute pipeline created");

    WGPUBufferDescriptor storageDesc{};
    storageDesc.label = sv("smoke_ext_out");
    storageDesc.size = sizeof(float) * 4;
    storageDesc.usage = WGPUBufferUsage_Storage | WGPUBufferUsage_CopySrc;
    WGPUBuffer storageBuf = wgpuDeviceCreateBuffer(device, &storageDesc);

    WGPUBufferDescriptor readDesc{};
    readDesc.label = sv("smoke_ext_readback");
    readDesc.size = sizeof(float) * 4;
    readDesc.usage = WGPUBufferUsage_MapRead | WGPUBufferUsage_CopyDst;
    WGPUBuffer readBuf = wgpuDeviceCreateBuffer(device, &readDesc);

    WGPUExternalTextureBindingEntry extEntry{};
    extEntry.chain.sType = WGPUSType_ExternalTextureBindingEntry;
    extEntry.externalTexture = extTex;

    WGPUBindGroupEntry bgEntries[2] = {};
    bgEntries[0].nextInChain = &extEntry.chain;
    bgEntries[0].binding = 0;
    bgEntries[0].textureView = nullptr;

    bgEntries[1].binding = 1;
    bgEntries[1].buffer = storageBuf;
    bgEntries[1].offset = 0;
    bgEntries[1].size = sizeof(float) * 4;

    WGPUBindGroupDescriptor bgDesc{};
    bgDesc.label = sv("smoke_ext_bg");
    bgDesc.layout = bgl;
    bgDesc.entryCount = 2;
    bgDesc.entries = bgEntries;

    WGPUBindGroup bg = (bgl && extTex && storageBuf) ? wgpuDeviceCreateBindGroup(device, &bgDesc) : nullptr;
    CHECK(bg != nullptr, "external texture bind group created via WGPUExternalTextureBindingEntry");

    if (pipeline && bg && storageBuf && readBuf)
    {
        float got[4] = {};
        const bool mapped =
            SubmitComputeAndReadback(instance, device, queue, pipeline, bg, storageBuf, readBuf, got, sizeof(got));
        CHECK(mapped, "external texture compute readback mapped");

        if (mapped)
        {
            const float expR = static_cast<float>(0x11) / 255.0f;
            const float expG = static_cast<float>(0x22) / 255.0f;
            const float expB = static_cast<float>(0x33) / 255.0f;
            const float expA = 1.0f;
            const bool match = std::fabs(got[0] - expR) < 1e-3f &&
                               std::fabs(got[1] - expG) < 1e-3f &&
                               std::fabs(got[2] - expB) < 1e-3f &&
                               std::fabs(got[3] - expA) < 1e-3f;
            if (!match)
            {
                fprintf(stderr,
                        "  EXT_TEX MISMATCH: got (%.4f, %.4f, %.4f, %.4f), expected (%.4f, %.4f, %.4f, %.4f)\n",
                        got[0], got[1], got[2], got[3], expR, expG, expB, expA);
            }

            CHECK(match, "external texture textureLoad returns [0x11/255, 0x22/255, 0x33/255, 1.0]");
        }
    }

    if (bgl && extTex && storageBuf)
    {
        wgpuPhasmaExternalTextureExpire(extTex);
        wgpuDevicePushErrorScope(device, WGPUErrorFilter_Validation);
        WGPUBindGroup expiredBg = wgpuDeviceCreateBindGroup(device, &bgDesc);
        const WGPUErrorType expireErr = PopValidationError(device);
        CHECK(expireErr == WGPUErrorType_Validation,
              "expired external texture triggers validation error on createBindGroup");
        if (expiredBg)
            wgpuBindGroupRelease(expiredBg);

        wgpuPhasmaExternalTextureRefresh(extTex);
        wgpuDevicePushErrorScope(device, WGPUErrorFilter_Validation);
        WGPUBindGroup refreshedBg = wgpuDeviceCreateBindGroup(device, &bgDesc);
        const WGPUErrorType refreshErr = PopValidationError(device);
        CHECK(refreshErr == WGPUErrorType_NoError && refreshedBg != nullptr,
              "refreshed external texture succeeds on createBindGroup");
        if (refreshedBg)
            wgpuBindGroupRelease(refreshedBg);
    }

    if (bg)
        wgpuBindGroupRelease(bg);
    if (readBuf)
        wgpuBufferRelease(readBuf);
    if (storageBuf)
        wgpuBufferRelease(storageBuf);
    if (pipeline)
        wgpuComputePipelineRelease(pipeline);
    if (pl)
        wgpuPipelineLayoutRelease(pl);
    if (bgl)
        wgpuBindGroupLayoutRelease(bgl);
    if (shader)
        wgpuShaderModuleRelease(shader);
    if (extTex)
        wgpuExternalTextureRelease(extTex);
    if (view)
        wgpuTextureViewRelease(view);
    if (tex)
        wgpuTextureRelease(tex);
}

#if defined(PE_WIN32)
static bool SubmitSurfaceClearPassNoWait(WGPUDevice device,
                                         WGPUQueue queue,
                                         WGPUTexture texture,
                                         const char *passLabel,
                                         WGPUColor clearColor)
{
    WGPUTextureView view = wgpuTextureCreateView(texture, nullptr);
    if (!view)
        return false;

    WGPUCommandEncoder enc = wgpuDeviceCreateCommandEncoder(device, nullptr);
    if (!enc)
    {
        wgpuTextureViewRelease(view);
        return false;
    }

    WGPURenderPassColorAttachment colorAtt{};
    colorAtt.view = view;
    colorAtt.depthSlice = WGPU_DEPTH_SLICE_UNDEFINED;
    colorAtt.loadOp = WGPULoadOp_Clear;
    colorAtt.storeOp = WGPUStoreOp_Store;
    colorAtt.clearValue = clearColor;

    WGPURenderPassDescriptor rpDesc{};
    rpDesc.label = sv(passLabel);
    rpDesc.colorAttachmentCount = 1;
    rpDesc.colorAttachments = &colorAtt;

    WGPURenderPassEncoder pass = wgpuCommandEncoderBeginRenderPass(enc, &rpDesc);
    if (pass)
    {
        wgpuRenderPassEncoderEnd(pass);
        wgpuRenderPassEncoderRelease(pass);
    }

    WGPUCommandBuffer cmd = wgpuCommandEncoderFinish(enc, nullptr);
    bool submitted = false;
    if (cmd)
    {
        wgpuQueueSubmit(queue, 1, &cmd);
        wgpuCommandBufferRelease(cmd);
        submitted = true;
    }

    wgpuCommandEncoderRelease(enc);
    wgpuTextureViewRelease(view);
    return submitted;
}
#endif

static void RunWindowsHwndSurfaceTest(WGPUInstance instance,
                                      WGPUAdapter adapter,
                                      WGPUDevice device,
                                      WGPUQueue queue)
{
    printf("\n--- 26. SurfaceSourceWindowsHWND Arbitrary Win32 HWND Surface ---\n");

#if defined(PE_WIN32)
    HINSTANCE hinst = GetModuleHandleW(nullptr);

    {
        WGPUSurfaceSourceWindowsHWND nullHwndSource{};
        nullHwndSource.chain.sType = WGPUSType_SurfaceSourceWindowsHWND;
        nullHwndSource.hinstance = hinst;
        nullHwndSource.hwnd = nullptr;

        WGPUSurfaceDescriptor nullDesc{};
        nullDesc.label = sv("smoke_null_hwnd_surface");
        nullDesc.nextInChain = &nullHwndSource.chain;

        WGPUSurface nullSurf = wgpuInstanceCreateSurface(instance, &nullDesc);
        CHECK(nullSurf == nullptr, "SurfaceSourceWindowsHWND with null hwnd returns nullptr");
        if (nullSurf)
            wgpuSurfaceRelease(nullSurf);
    }

    {
        WGPUSurfaceSourceMetalLayer metalSource{};
        metalSource.chain.sType = WGPUSType_SurfaceSourceMetalLayer;
        metalSource.layer = reinterpret_cast<void *>(static_cast<uintptr_t>(0x1));

        WGPUSurfaceDescriptor metalDesc{};
        metalDesc.label = sv("smoke_metal_surface");
        metalDesc.nextInChain = &metalSource.chain;

        WGPUSurface metalSurf = wgpuInstanceCreateSurface(instance, &metalDesc);
        CHECK(metalSurf == nullptr, "SurfaceSourceMetalLayer returns nullptr on Windows");
        if (metalSurf)
            wgpuSurfaceRelease(metalSurf);
    }

    constexpr DWORD style = WS_OVERLAPPEDWINDOW;
    HWND hwnd = CreateWindowExW(0,
                                L"STATIC",
                                L"WebGPUSmokeHwnd",
                                style,
                                0,
                                0,
                                256,
                                192,
                                nullptr,
                                nullptr,
                                hinst,
                                nullptr);
    CHECK(hwnd != nullptr, "hidden resizable Win32 window created");
    if (!hwnd)
        return;

    RECT clientRect{};
    const bool clientOk = GetClientRect(hwnd, &clientRect) != 0 &&
                          (clientRect.right - clientRect.left) > 0 &&
                          (clientRect.bottom - clientRect.top) > 0;
    CHECK(clientOk, "hidden Win32 window has non-zero client area");

    WGPUSurfaceSourceWindowsHWND hwndSource{};
    hwndSource.chain.sType = WGPUSType_SurfaceSourceWindowsHWND;
    hwndSource.hinstance = hinst;
    hwndSource.hwnd = hwnd;

    WGPUSurfaceDescriptor surfDesc{};
    surfDesc.label = sv("smoke_hwnd_surface");
    surfDesc.nextInChain = &hwndSource.chain;

    WGPUSurface surf = wgpuInstanceCreateSurface(instance, &surfDesc);
    CHECK(surf != nullptr, "wgpuInstanceCreateSurface succeeds for arbitrary Win32 HWND");

    if (surf)
    {
        WGPUSurfaceCapabilities caps{};
        const WGPUStatus capsStatus = wgpuSurfaceGetCapabilities(surf, adapter, &caps);
        CHECK(capsStatus == WGPUStatus_Success, "wgpuSurfaceGetCapabilities succeeds");
        CHECK(caps.formatCount > 0 && caps.formats != nullptr,
              "Win32 HWND surface capabilities report supported formats");

        const WGPUTextureFormat chosenFormat =
            (capsStatus == WGPUStatus_Success && caps.formatCount > 0 && caps.formats)
                ? caps.formats[0]
                : WGPUTextureFormat_Undefined;
        if (capsStatus == WGPUStatus_Success)
            wgpuSurfaceCapabilitiesFreeMembers(caps);

        if (chosenFormat != WGPUTextureFormat_Undefined)
        {
            WGPUSurfaceConfiguration cfg{};
            cfg.device = device;
            cfg.format = chosenFormat;
            cfg.usage = WGPUTextureUsage_RenderAttachment;
            cfg.width = clientRect.right;
            cfg.height = clientRect.bottom;
            cfg.presentMode = WGPUPresentMode_Fifo;
            cfg.alphaMode = WGPUCompositeAlphaMode_Opaque;
            wgpuSurfaceConfigure(surf, &cfg);

            WGPUSurfaceTexture surfTex{};
            wgpuSurfaceGetCurrentTexture(surf, &surfTex);
            CHECK(surfTex.status == WGPUSurfaceGetCurrentTextureStatus_SuccessOptimal,
                  "Win32 HWND surface getCurrentTexture returns SuccessOptimal");
            CHECK(surfTex.texture != nullptr,
                  "Win32 HWND surface getCurrentTexture returns non-null texture");

            if (surfTex.texture)
            {
                WGPUTextureView surfView = wgpuTextureCreateView(surfTex.texture, nullptr);
                CHECK(surfView != nullptr, "Win32 HWND surface texture view created");

                if (surfView)
                {
                    WGPUCommandEncoder enc = wgpuDeviceCreateCommandEncoder(device, nullptr);
                    WGPURenderPassColorAttachment colorAtt{};
                    colorAtt.view = surfView;
                    colorAtt.depthSlice = WGPU_DEPTH_SLICE_UNDEFINED;
                    colorAtt.loadOp = WGPULoadOp_Clear;
                    colorAtt.storeOp = WGPUStoreOp_Store;
                    colorAtt.clearValue = {0.1, 0.2, 0.3, 1.0};

                    WGPURenderPassDescriptor rpDesc{};
                    rpDesc.label = sv("smoke_hwnd_clear_pass");
                    rpDesc.colorAttachmentCount = 1;
                    rpDesc.colorAttachments = &colorAtt;

                    WGPURenderPassEncoder pass =
                        enc ? wgpuCommandEncoderBeginRenderPass(enc, &rpDesc) : nullptr;
                    if (pass)
                    {
                        wgpuRenderPassEncoderEnd(pass);
                        wgpuRenderPassEncoderRelease(pass);
                    }

                    if (enc)
                    {
                        WGPUCommandBuffer cmd = wgpuCommandEncoderFinish(enc, nullptr);
                        if (cmd)
                        {
                            wgpuQueueSubmit(queue, 1, &cmd);
                            wgpuCommandBufferRelease(cmd);

                            WGPUQueueWorkDoneCallbackInfo doneCb{};
                            doneCb.mode = WGPUCallbackMode_WaitAnyOnly;
                            doneCb.callback = [](WGPUQueueWorkDoneStatus,
                                                 WGPUStringView,
                                                 void *,
                                                 void *) {};
                            WGPUFuture doneFuture = wgpuQueueOnSubmittedWorkDone(queue, doneCb);
                            WGPUFutureWaitInfo waitInfo{doneFuture, WGPU_FALSE};
                            wgpuInstanceWaitAny(instance, 1, &waitInfo, UINT64_MAX);
                        }

                        wgpuCommandEncoderRelease(enc);
                    }

                    wgpuTextureViewRelease(surfView);
                }

                const WGPUStatus presentStatus = wgpuSurfacePresent(surf);
                CHECK(presentStatus == WGPUStatus_Success, "Win32 HWND surface present succeeds");

                wgpuTextureRelease(surfTex.texture);
            }

            // Exceed the swapchain image count without presenting, with and without unconfigure.
            for (bool unconfigure : {false, true})
            {
                for (int frame = 0; frame < 8; ++frame)
                {
                    WGPUSurfaceTexture dropped{};
                    wgpuSurfaceGetCurrentTexture(surf, &dropped);
                    const bool acquired =
                        dropped.status == WGPUSurfaceGetCurrentTextureStatus_SuccessOptimal &&
                        dropped.texture != nullptr;
                    CHECK(acquired, "Win32 HWND surface reacquires after same-size configure without present");

                    if (dropped.texture)
                        wgpuTextureRelease(dropped.texture);

                    if (unconfigure)
                        wgpuSurfaceUnconfigure(surf);

                    wgpuSurfaceConfigure(surf, &cfg);
                    if (!acquired)
                        break;
                }
            }

            // Unconfigure while GPU work targeting a swapchain texture view is still in flight
            // (no manual wait-idle), then reconfigure at a new size (RebuildSwapchain) and
            // unconfigure + release after another in-flight submission.
            WGPUSurfaceTexture inFlightTex{};
            wgpuSurfaceGetCurrentTexture(surf, &inFlightTex);
            const bool inFlightAcquired =
                inFlightTex.status == WGPUSurfaceGetCurrentTextureStatus_SuccessOptimal &&
                inFlightTex.texture != nullptr;
            CHECK(inFlightAcquired,
                  "Win32 HWND surface acquires frame before in-flight unconfigure");

            if (inFlightTex.texture)
            {
                const bool submitted = SubmitSurfaceClearPassNoWait(device,
                                                                    queue,
                                                                    inFlightTex.texture,
                                                                    "smoke_hwnd_inflight_unconfigure",
                                                                    {0.3, 0.2, 0.1, 1.0});
                CHECK(submitted,
                      "Win32 HWND surface submits in-flight clear pass before unconfigure");
                wgpuTextureRelease(inFlightTex.texture);
            }

            wgpuSurfaceUnconfigure(surf);

            const UINT flags = SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE;
            const bool resized = ::SetWindowPos(hwnd, nullptr, 0, 0, 384, 288, flags) && GetClientRect(hwnd, &clientRect);
            const bool grew = clientRect.right > static_cast<LONG>(cfg.width) &&
                              clientRect.bottom > static_cast<LONG>(cfg.height);
            CHECK(resized && grew, "hidden Win32 client grew in both dimensions");
            cfg.width = clientRect.right;
            cfg.height = clientRect.bottom;
            wgpuSurfaceConfigure(surf, &cfg);

            WGPUSurfaceTexture reconfigTex{};
            wgpuSurfaceGetCurrentTexture(surf, &reconfigTex);
            const bool reconfigAcquired =
                reconfigTex.status == WGPUSurfaceGetCurrentTextureStatus_SuccessOptimal &&
                reconfigTex.texture != nullptr;
            CHECK(reconfigAcquired,
                  "Win32 HWND surface acquires frame after in-flight unconfigure and reconfigure");

            if (reconfigTex.texture)
            {
                CHECK(wgpuTextureGetWidth(reconfigTex.texture) == cfg.width &&
                          wgpuTextureGetHeight(reconfigTex.texture) == cfg.height,
                      "reconfigured Win32 texture matches the resized client");

                const bool submitted = SubmitSurfaceClearPassNoWait(device,
                                                                    queue,
                                                                    reconfigTex.texture,
                                                                    "smoke_hwnd_inflight_release",
                                                                    {0.2, 0.3, 0.1, 1.0});
                CHECK(submitted,
                      "Win32 HWND surface submits in-flight clear pass before surface release");
                wgpuTextureRelease(reconfigTex.texture);
            }

            wgpuSurfaceUnconfigure(surf);
        }

        wgpuSurfaceRelease(surf);
    }

    CHECK(::IsWindow(hwnd) != 0, "wgpuSurfaceRelease preserves caller-owned Win32 HWND");
    ::DestroyWindow(hwnd);
#else
    (void)instance;
    (void)adapter;
    (void)device;
    (void)queue;
    printf("  SKIP: Win32-only test\n");
#endif
}

static void RunDepth24Stencil8AspectViewsSubtest(WGPUInstance instance,
                                                 WGPUDevice device,
                                                 WGPUQueue queue)
{
    WGPUTextureDescriptor dsDesc{};
    dsDesc.label = sv("smoke_ds24s8_aspect");
    dsDesc.usage = WGPUTextureUsage_RenderAttachment |
                   WGPUTextureUsage_TextureBinding |
                   WGPUTextureUsage_CopyDst;
    dsDesc.dimension = WGPUTextureDimension_2D;
    dsDesc.size = {4, 4, 1};
    dsDesc.format = WGPUTextureFormat_Depth24PlusStencil8;
    dsDesc.mipLevelCount = 1;
    dsDesc.sampleCount = 1;
    WGPUTexture dsTex = wgpuDeviceCreateTexture(device, &dsDesc);
    CHECK(dsTex != nullptr, "Depth24PlusStencil8 aspect-view texture created");

    WGPUTextureViewDescriptor attViewDesc{};
    attViewDesc.label = sv("smoke_ds24s8_att");
    attViewDesc.format = WGPUTextureFormat_Depth24PlusStencil8;
    attViewDesc.dimension = WGPUTextureViewDimension_2D;
    attViewDesc.aspect = WGPUTextureAspect_All;
    attViewDesc.baseMipLevel = 0;
    attViewDesc.mipLevelCount = 1;
    attViewDesc.baseArrayLayer = 0;
    attViewDesc.arrayLayerCount = 1;
    attViewDesc.usage = WGPUTextureUsage_RenderAttachment;
    WGPUTextureView attView = dsTex ? wgpuTextureCreateView(dsTex, &attViewDesc) : nullptr;
    CHECK(attView != nullptr, "Depth24PlusStencil8 attachment view created");

    WGPUTextureViewDescriptor depthViewDesc{};
    depthViewDesc.label = sv("smoke_ds24s8_depth");
    depthViewDesc.format = WGPUTextureFormat_Undefined;
    depthViewDesc.dimension = WGPUTextureViewDimension_2D;
    depthViewDesc.aspect = WGPUTextureAspect_DepthOnly;
    depthViewDesc.baseMipLevel = 0;
    depthViewDesc.mipLevelCount = 1;
    depthViewDesc.baseArrayLayer = 0;
    depthViewDesc.arrayLayerCount = 1;
    depthViewDesc.usage = WGPUTextureUsage_TextureBinding;
    WGPUTextureView depthView = dsTex ? wgpuTextureCreateView(dsTex, &depthViewDesc) : nullptr;
    CHECK(depthView != nullptr, "Depth24PlusStencil8 DepthOnly SRV view created");

    WGPUTextureViewDescriptor stencilViewDesc{};
    stencilViewDesc.label = sv("smoke_ds24s8_stencil");
    stencilViewDesc.format = WGPUTextureFormat_Undefined;
    stencilViewDesc.dimension = WGPUTextureViewDimension_2D;
    stencilViewDesc.aspect = WGPUTextureAspect_StencilOnly;
    stencilViewDesc.baseMipLevel = 0;
    stencilViewDesc.mipLevelCount = 1;
    stencilViewDesc.baseArrayLayer = 0;
    stencilViewDesc.arrayLayerCount = 1;
    stencilViewDesc.usage = WGPUTextureUsage_TextureBinding;
    WGPUTextureView stencilView = dsTex ? wgpuTextureCreateView(dsTex, &stencilViewDesc) : nullptr;
    CHECK(stencilView != nullptr, "Depth24PlusStencil8 StencilOnly SRV view created");

    const char *wgsl = R"(
@group(0) @binding(0) var depthTex: texture_depth_2d;
@group(0) @binding(1) var stencilTex: texture_2d<u32>;
@group(0) @binding(2) var<storage, read_write> outBuf: array<u32, 2>;

@compute @workgroup_size(1)
fn main() {
    let d: f32 = textureLoad(depthTex, vec2i(1, 1), 0);
    let s: vec4u = textureLoad(stencilTex, vec2i(1, 1), 0);
    outBuf[0] = bitcast<u32>(d);
    outBuf[1] = s.x;
}
)";

    WGPUShaderModule shader = CreateWgslShader(device, "smoke_ds_aspect_shader", wgsl);
    CHECK(shader != nullptr, "Depth24PlusStencil8 aspect-view compute shader created");

    WGPUBindGroupLayoutEntry bglEntries[3] = {};
    bglEntries[0].binding = 0;
    bglEntries[0].visibility = WGPUShaderStage_Compute;
    bglEntries[0].texture.sampleType = WGPUTextureSampleType_Depth;
    bglEntries[0].texture.viewDimension = WGPUTextureViewDimension_2D;

    bglEntries[1].binding = 1;
    bglEntries[1].visibility = WGPUShaderStage_Compute;
    bglEntries[1].texture.sampleType = WGPUTextureSampleType_Uint;
    bglEntries[1].texture.viewDimension = WGPUTextureViewDimension_2D;

    bglEntries[2].binding = 2;
    bglEntries[2].visibility = WGPUShaderStage_Compute;
    bglEntries[2].buffer.type = WGPUBufferBindingType_Storage;
    bglEntries[2].buffer.minBindingSize = sizeof(uint32_t) * 2;

    WGPUBindGroupLayoutDescriptor bglDesc{};
    bglDesc.label = sv("smoke_ds_aspect_bgl");
    bglDesc.entryCount = 3;
    bglDesc.entries = bglEntries;
    WGPUBindGroupLayout bgl = wgpuDeviceCreateBindGroupLayout(device, &bglDesc);

    WGPUPipelineLayoutDescriptor plDesc{};
    plDesc.label = sv("smoke_ds_aspect_pl");
    plDesc.bindGroupLayoutCount = 1;
    plDesc.bindGroupLayouts = &bgl;
    WGPUPipelineLayout pl = bgl ? wgpuDeviceCreatePipelineLayout(device, &plDesc) : nullptr;

    WGPUComputePipelineDescriptor cpDesc{};
    cpDesc.label = sv("smoke_ds_aspect_pipe");
    cpDesc.layout = pl;
    cpDesc.compute.module = shader;
    cpDesc.compute.entryPoint = sv("main");
    WGPUComputePipeline pipeline =
        (shader && pl) ? wgpuDeviceCreateComputePipeline(device, &cpDesc) : nullptr;
    CHECK(pipeline != nullptr, "Depth24PlusStencil8 aspect-view compute pipeline created");

    WGPUBufferDescriptor storageDesc{};
    storageDesc.label = sv("smoke_ds_aspect_out");
    storageDesc.size = 16;
    storageDesc.usage = WGPUBufferUsage_Storage | WGPUBufferUsage_CopySrc;
    WGPUBuffer storageBuf = wgpuDeviceCreateBuffer(device, &storageDesc);

    WGPUBufferDescriptor readDesc{};
    readDesc.label = sv("smoke_ds_aspect_readback");
    readDesc.size = 16;
    readDesc.usage = WGPUBufferUsage_MapRead | WGPUBufferUsage_CopyDst;
    WGPUBuffer readBuf = wgpuDeviceCreateBuffer(device, &readDesc);

    WGPUBindGroupEntry bgEntries[3] = {};
    bgEntries[0].binding = 0;
    bgEntries[0].textureView = depthView;
    bgEntries[1].binding = 1;
    bgEntries[1].textureView = stencilView;
    bgEntries[2].binding = 2;
    bgEntries[2].buffer = storageBuf;
    bgEntries[2].offset = 0;
    bgEntries[2].size = sizeof(uint32_t) * 2;

    WGPUBindGroupDescriptor bgDesc{};
    bgDesc.label = sv("smoke_ds_aspect_bg");
    bgDesc.layout = bgl;
    bgDesc.entryCount = 3;
    bgDesc.entries = bgEntries;
    WGPUBindGroup bg =
        (bgl && depthView && stencilView && storageBuf) ? wgpuDeviceCreateBindGroup(device, &bgDesc) : nullptr;
    CHECK(bg != nullptr, "Depth24PlusStencil8 aspect-view bind group created");

    if (attView && pipeline && bg && storageBuf && readBuf)
    {
        WGPUCommandEncoder enc = wgpuDeviceCreateCommandEncoder(device, nullptr);
        if (enc)
        {
            WGPURenderPassDepthStencilAttachment dsAtt{};
            dsAtt.view = attView;
            dsAtt.depthLoadOp = WGPULoadOp_Clear;
            dsAtt.depthStoreOp = WGPUStoreOp_Store;
            dsAtt.depthClearValue = 0.5f;
            dsAtt.depthReadOnly = WGPU_FALSE;
            dsAtt.stencilLoadOp = WGPULoadOp_Clear;
            dsAtt.stencilStoreOp = WGPUStoreOp_Store;
            dsAtt.stencilClearValue = 0x5Au;
            dsAtt.stencilReadOnly = WGPU_FALSE;

            WGPURenderPassDescriptor rpDesc{};
            rpDesc.label = sv("smoke_ds_aspect_clear");
            rpDesc.colorAttachmentCount = 0;
            rpDesc.colorAttachments = nullptr;
            rpDesc.depthStencilAttachment = &dsAtt;

            WGPURenderPassEncoder rpass = wgpuCommandEncoderBeginRenderPass(enc, &rpDesc);
            if (rpass)
            {
                wgpuRenderPassEncoderEnd(rpass);
                wgpuRenderPassEncoderRelease(rpass);
            }

            WGPUComputePassEncoder cpass = wgpuCommandEncoderBeginComputePass(enc, nullptr);
            if (cpass)
            {
                wgpuComputePassEncoderSetPipeline(cpass, pipeline);
                wgpuComputePassEncoderSetBindGroup(cpass, 0, bg, 0, nullptr);
                wgpuComputePassEncoderDispatchWorkgroups(cpass, 1, 1, 1);
                wgpuComputePassEncoderEnd(cpass);
                wgpuComputePassEncoderRelease(cpass);
            }

            wgpuCommandEncoderCopyBufferToBuffer(enc, storageBuf, 0, readBuf, 0, sizeof(uint32_t) * 2);

            WGPUCommandBuffer cmd = wgpuCommandEncoderFinish(enc, nullptr);
            if (cmd)
            {
                wgpuQueueSubmit(queue, 1, &cmd);
                wgpuCommandBufferRelease(cmd);
            }

            wgpuCommandEncoderRelease(enc);
        }

        uint32_t got[2] = {};
        const bool mapped = ReadbackBuffer(instance, readBuf, got, sizeof(got));
        CHECK(mapped, "Depth24PlusStencil8 aspect-view compute readback mapped");
        if (mapped)
        {
            float depthVal = 0.0f;
            std::memcpy(&depthVal, &got[0], sizeof(depthVal));
            const bool depthOk = std::fabs(depthVal - 0.5f) < 1e-3f;
            const bool stencilOk = (got[1] == 0x5Au);
            if (!depthOk || !stencilOk)
            {
                fprintf(stderr,
                        "  DS_ASPECT MISMATCH: depth=%.6f (expected 0.5), stencil=0x%02X (expected 0x5A)\n",
                        depthVal, got[1]);
            }

            CHECK(depthOk, "DepthOnly view textureLoad reads cleared depth ~= 0.5");
            CHECK(stencilOk, "StencilOnly view textureLoad reads cleared stencil == 0x5A");
        }
    }

    if (bg)
        wgpuBindGroupRelease(bg);
    if (readBuf)
        wgpuBufferRelease(readBuf);
    if (storageBuf)
        wgpuBufferRelease(storageBuf);
    if (pipeline)
        wgpuComputePipelineRelease(pipeline);
    if (pl)
        wgpuPipelineLayoutRelease(pl);
    if (bgl)
        wgpuBindGroupLayoutRelease(bgl);
    if (shader)
        wgpuShaderModuleRelease(shader);
    if (stencilView)
        wgpuTextureViewRelease(stencilView);
    if (depthView)
        wgpuTextureViewRelease(depthView);
    if (attView)
        wgpuTextureViewRelease(attView);
    if (dsTex)
        wgpuTextureRelease(dsTex);
}

static void RunTextureSwizzleReadbackSubtest(WGPUInstance instance, WGPUAdapter adapter)
{
    if (wgpuAdapterHasFeature(adapter, WGPUFeatureName_TextureComponentSwizzle) != WGPU_TRUE)
    {
        printf("  SKIP: adapter does not advertise texture-component-swizzle\n");
        return;
    }

    WGPUAdapter swAdapter = nullptr;
    WGPUDevice swDev = nullptr;
    WGPUQueue swQueue = nullptr;
    const bool created = RequestFeatureDevice(
        instance, WGPUFeatureName_TextureComponentSwizzle, swAdapter, swDev, swQueue);
    CHECK(created, "device created with texture-component-swizzle");
    if (!created)
        return;

    WGPUTextureDescriptor texDesc{};
    texDesc.label = sv("smoke_swizzle_tex");
    texDesc.usage = WGPUTextureUsage_TextureBinding | WGPUTextureUsage_CopyDst;
    texDesc.dimension = WGPUTextureDimension_2D;
    texDesc.size = {2, 2, 1};
    texDesc.format = WGPUTextureFormat_RGBA8Unorm;
    texDesc.mipLevelCount = 1;
    texDesc.sampleCount = 1;
    WGPUTexture tex = wgpuDeviceCreateTexture(swDev, &texDesc);
    CHECK(tex != nullptr, "swizzle RGBA8Unorm texture created");

    const uint8_t pixels[16] = {
        10u,
        20u,
        30u,
        40u,
        10u,
        20u,
        30u,
        40u,
        10u,
        20u,
        30u,
        40u,
        10u,
        20u,
        30u,
        40u,
    };
    if (tex)
    {
        WGPUTexelCopyTextureInfo dst{};
        dst.texture = tex;
        dst.mipLevel = 0;
        dst.origin = {0, 0, 0};
        dst.aspect = WGPUTextureAspect_All;

        WGPUTexelCopyBufferLayout layout{};
        layout.offset = 0;
        layout.bytesPerRow = 8;
        layout.rowsPerImage = 2;

        const WGPUExtent3D writeExtent{2, 2, 1};
        wgpuQueueWriteTexture(swQueue, &dst, pixels, sizeof(pixels), &layout, &writeExtent);
    }

    WGPUTextureComponentSwizzleDescriptor swizzleDesc{};
    swizzleDesc.chain.sType = WGPUSType_TextureComponentSwizzleDescriptor;
    swizzleDesc.swizzle.r = WGPUComponentSwizzle_B;
    swizzleDesc.swizzle.g = WGPUComponentSwizzle_G;
    swizzleDesc.swizzle.b = WGPUComponentSwizzle_R;
    swizzleDesc.swizzle.a = WGPUComponentSwizzle_One;

    WGPUTextureViewDescriptor viewDesc{};
    viewDesc.nextInChain = &swizzleDesc.chain;
    viewDesc.label = sv("smoke_swizzle_view");
    viewDesc.format = WGPUTextureFormat_RGBA8Unorm;
    viewDesc.dimension = WGPUTextureViewDimension_2D;
    viewDesc.aspect = WGPUTextureAspect_All;
    viewDesc.baseMipLevel = 0;
    viewDesc.mipLevelCount = 1;
    viewDesc.baseArrayLayer = 0;
    viewDesc.arrayLayerCount = 1;
    viewDesc.usage = WGPUTextureUsage_TextureBinding;
    WGPUTextureView view = tex ? wgpuTextureCreateView(tex, &viewDesc) : nullptr;
    CHECK(view != nullptr, "non-identity SRV swizzle view {B, G, R, One} created");

    const char *wgsl = R"(
@group(0) @binding(0) var srcTex: texture_2d<f32>;
@group(0) @binding(1) var<storage, read_write> outBuf: array<f32, 4>;

@compute @workgroup_size(1)
fn main() {
    let px = textureLoad(srcTex, vec2i(0, 0), 0);
    outBuf[0] = px.r;
    outBuf[1] = px.g;
    outBuf[2] = px.b;
    outBuf[3] = px.a;
}
)";

    WGPUShaderModule shader = CreateWgslShader(swDev, "smoke_swizzle_shader", wgsl);

    WGPUBindGroupLayoutEntry bglEntries[2] = {};
    bglEntries[0].binding = 0;
    bglEntries[0].visibility = WGPUShaderStage_Compute;
    bglEntries[0].texture.sampleType = WGPUTextureSampleType_Float;
    bglEntries[0].texture.viewDimension = WGPUTextureViewDimension_2D;

    bglEntries[1].binding = 1;
    bglEntries[1].visibility = WGPUShaderStage_Compute;
    bglEntries[1].buffer.type = WGPUBufferBindingType_Storage;
    bglEntries[1].buffer.minBindingSize = sizeof(float) * 4;

    WGPUBindGroupLayoutDescriptor bglDesc{};
    bglDesc.label = sv("smoke_swizzle_bgl");
    bglDesc.entryCount = 2;
    bglDesc.entries = bglEntries;
    WGPUBindGroupLayout bgl = wgpuDeviceCreateBindGroupLayout(swDev, &bglDesc);

    WGPUPipelineLayoutDescriptor plDesc{};
    plDesc.label = sv("smoke_swizzle_pl");
    plDesc.bindGroupLayoutCount = 1;
    plDesc.bindGroupLayouts = &bgl;
    WGPUPipelineLayout pl = bgl ? wgpuDeviceCreatePipelineLayout(swDev, &plDesc) : nullptr;

    WGPUComputePipelineDescriptor cpDesc{};
    cpDesc.label = sv("smoke_swizzle_pipe");
    cpDesc.layout = pl;
    cpDesc.compute.module = shader;
    cpDesc.compute.entryPoint = sv("main");
    WGPUComputePipeline pipeline =
        (shader && pl) ? wgpuDeviceCreateComputePipeline(swDev, &cpDesc) : nullptr;
    CHECK(pipeline != nullptr, "swizzle compute pipeline created");

    WGPUBufferDescriptor storageDesc{};
    storageDesc.label = sv("smoke_swizzle_out");
    storageDesc.size = sizeof(float) * 4;
    storageDesc.usage = WGPUBufferUsage_Storage | WGPUBufferUsage_CopySrc;
    WGPUBuffer storageBuf = wgpuDeviceCreateBuffer(swDev, &storageDesc);

    WGPUBufferDescriptor readDesc{};
    readDesc.label = sv("smoke_swizzle_readback");
    readDesc.size = sizeof(float) * 4;
    readDesc.usage = WGPUBufferUsage_MapRead | WGPUBufferUsage_CopyDst;
    WGPUBuffer readBuf = wgpuDeviceCreateBuffer(swDev, &readDesc);

    WGPUBindGroupEntry bgEntries[2] = {};
    bgEntries[0].binding = 0;
    bgEntries[0].textureView = view;
    bgEntries[1].binding = 1;
    bgEntries[1].buffer = storageBuf;
    bgEntries[1].offset = 0;
    bgEntries[1].size = sizeof(float) * 4;

    WGPUBindGroupDescriptor bgDesc{};
    bgDesc.label = sv("smoke_swizzle_bg");
    bgDesc.layout = bgl;
    bgDesc.entryCount = 2;
    bgDesc.entries = bgEntries;
    WGPUBindGroup bg = (bgl && view && storageBuf) ? wgpuDeviceCreateBindGroup(swDev, &bgDesc) : nullptr;

    if (pipeline && bg && storageBuf && readBuf)
    {
        float got[4] = {};
        const bool mapped =
            SubmitComputeAndReadback(instance, swDev, swQueue, pipeline, bg, storageBuf, readBuf, got, sizeof(got));
        CHECK(mapped, "swizzle readback mapped");
        if (mapped)
        {
            const float expR = 30.0f / 255.0f;
            const float expG = 20.0f / 255.0f;
            const float expB = 10.0f / 255.0f;
            const float expA = 1.0f;
            const bool match = std::fabs(got[0] - expR) < 1e-3f &&
                               std::fabs(got[1] - expG) < 1e-3f &&
                               std::fabs(got[2] - expB) < 1e-3f &&
                               std::fabs(got[3] - expA) < 1e-3f;
            if (!match)
            {
                fprintf(stderr,
                        "  SWIZZLE MISMATCH: got (%.4f, %.4f, %.4f, %.4f), expected (%.4f, %.4f, %.4f, %.4f)\n",
                        got[0], got[1], got[2], got[3], expR, expG, expB, expA);
            }

            CHECK(match, "SRV swizzle {B, G, R, One} maps [10,20,30,40] to [30/255, 20/255, 10/255, 1.0]");
        }
    }

    if (bg)
        wgpuBindGroupRelease(bg);
    if (readBuf)
        wgpuBufferRelease(readBuf);
    if (storageBuf)
        wgpuBufferRelease(storageBuf);
    if (pipeline)
        wgpuComputePipelineRelease(pipeline);
    if (pl)
        wgpuPipelineLayoutRelease(pl);
    if (bgl)
        wgpuBindGroupLayoutRelease(bgl);
    if (shader)
        wgpuShaderModuleRelease(shader);
    if (view)
        wgpuTextureViewRelease(view);
    if (tex)
        wgpuTextureRelease(tex);

    wgpuDeviceDestroy(swDev);
    wgpuQueueRelease(swQueue);
    wgpuDeviceRelease(swDev);
    wgpuAdapterRelease(swAdapter);
}

static void RunQueueWriteTextureStencilAndPartialSubtest(WGPUInstance instance,
                                                         WGPUDevice device,
                                                         WGPUQueue queue)
{
    constexpr uint32_t kDim = 4;
    constexpr uint32_t kBytesPerRow = 256;
    constexpr uint64_t kReadSize = static_cast<uint64_t>(kDim) * kBytesPerRow;

    WGPUBufferDescriptor readDesc{};
    readDesc.label = sv("smoke_wt_readback");
    readDesc.size = kReadSize;
    readDesc.usage = WGPUBufferUsage_MapRead | WGPUBufferUsage_CopyDst;
    WGPUBuffer readBuf = wgpuDeviceCreateBuffer(device, &readDesc);

    // Stencil8 full upload via wgpuQueueWriteTexture.
    WGPUTextureDescriptor stencilDesc{};
    stencilDesc.label = sv("smoke_wt_stencil8");
    stencilDesc.usage = WGPUTextureUsage_CopyDst | WGPUTextureUsage_CopySrc;
    stencilDesc.dimension = WGPUTextureDimension_2D;
    stencilDesc.size = {kDim, kDim, 1};
    stencilDesc.format = WGPUTextureFormat_Stencil8;
    stencilDesc.mipLevelCount = 1;
    stencilDesc.sampleCount = 1;
    WGPUTexture stencilTex = wgpuDeviceCreateTexture(device, &stencilDesc);
    CHECK(stencilTex != nullptr, "Stencil8 texture created for queue writeTexture");

    if (stencilTex && readBuf)
    {
        uint8_t stencilData[16] = {};
        for (uint32_t i = 0; i < 16; ++i)
            stencilData[i] = static_cast<uint8_t>(0xA1u + i);

        WGPUTexelCopyTextureInfo dst{};
        dst.texture = stencilTex;
        dst.mipLevel = 0;
        dst.origin = {0, 0, 0};
        dst.aspect = WGPUTextureAspect_StencilOnly;

        WGPUTexelCopyBufferLayout layout{};
        layout.offset = 0;
        layout.bytesPerRow = kDim;
        layout.rowsPerImage = kDim;

        const WGPUExtent3D writeExtent{kDim, kDim, 1};
        wgpuQueueWriteTexture(queue, &dst, stencilData, sizeof(stencilData), &layout, &writeExtent);

        std::vector<uint8_t> gotBytes;
        const bool mapped = ReadbackTexture4x4(
            instance, device, queue, stencilTex, WGPUTextureAspect_StencilOnly, readBuf, kBytesPerRow, gotBytes);
        CHECK(mapped, "Stencil8 queue writeTexture readback mapped");

        bool match = mapped;
        for (uint32_t y = 0; y < kDim && match; ++y)
        {
            for (uint32_t x = 0; x < kDim; ++x)
            {
                const uint8_t got = gotBytes[static_cast<size_t>(y) * kBytesPerRow + x];
                const uint8_t exp = stencilData[y * kDim + x];
                if (got != exp)
                {
                    fprintf(stderr,
                            "  WT_STENCIL8 MISMATCH at (%u,%u): got 0x%02X, expected 0x%02X\n",
                            x, y, got, exp);
                    match = false;
                    break;
                }
            }
        }

        CHECK(match, "wgpuQueueWriteTexture Stencil8 round-trips 0xA1..0xB0 exactly");
    }

    if (stencilTex)
        wgpuTextureRelease(stencilTex);

    // Partial 2x2 RGBA8Unorm subresource upload at origin (2, 2, 0).
    WGPUTextureDescriptor colorDesc{};
    colorDesc.label = sv("smoke_wt_partial_rgba8");
    colorDesc.usage = WGPUTextureUsage_CopyDst | WGPUTextureUsage_CopySrc;
    colorDesc.dimension = WGPUTextureDimension_2D;
    colorDesc.size = {kDim, kDim, 1};
    colorDesc.format = WGPUTextureFormat_RGBA8Unorm;
    colorDesc.mipLevelCount = 1;
    colorDesc.sampleCount = 1;
    WGPUTexture colorTex = wgpuDeviceCreateTexture(device, &colorDesc);
    CHECK(colorTex != nullptr, "RGBA8Unorm texture created for partial queue writeTexture");

    if (colorTex && readBuf)
    {
        const uint8_t zeros[kDim * kDim * 4] = {};
        WGPUTexelCopyTextureInfo fullDst{};
        fullDst.texture = colorTex;
        fullDst.mipLevel = 0;
        fullDst.origin = {0, 0, 0};
        fullDst.aspect = WGPUTextureAspect_All;

        WGPUTexelCopyBufferLayout fullLayout{};
        fullLayout.offset = 0;
        fullLayout.bytesPerRow = kDim * 4;
        fullLayout.rowsPerImage = kDim;

        const WGPUExtent3D fullExtent{kDim, kDim, 1};
        wgpuQueueWriteTexture(queue, &fullDst, zeros, sizeof(zeros), &fullLayout, &fullExtent);

        const uint8_t patch[16] = {
            0x10u,
            0x20u,
            0x30u,
            0xFFu,
            0x40u,
            0x50u,
            0x60u,
            0xFFu,
            0x70u,
            0x80u,
            0x90u,
            0xFFu,
            0xA0u,
            0xB0u,
            0xC0u,
            0xFFu,
        };
        WGPUTexelCopyTextureInfo patchDst{};
        patchDst.texture = colorTex;
        patchDst.mipLevel = 0;
        patchDst.origin = {2, 2, 0};
        patchDst.aspect = WGPUTextureAspect_All;

        WGPUTexelCopyBufferLayout patchLayout{};
        patchLayout.offset = 0;
        patchLayout.bytesPerRow = 8;
        patchLayout.rowsPerImage = 2;

        const WGPUExtent3D patchExtent{2, 2, 1};
        wgpuQueueWriteTexture(queue, &patchDst, patch, sizeof(patch), &patchLayout, &patchExtent);

        std::vector<uint8_t> gotBytes;
        const bool mapped = ReadbackTexture4x4(
            instance, device, queue, colorTex, WGPUTextureAspect_All, readBuf, kBytesPerRow, gotBytes);
        CHECK(mapped, "partial RGBA8Unorm queue writeTexture readback mapped");

        bool untouchedOk = mapped;
        bool patchOk = mapped;
        for (uint32_t y = 0; y < kDim && (untouchedOk || patchOk); ++y)
        {
            for (uint32_t x = 0; x < kDim; ++x)
            {
                const uint8_t *px = gotBytes.data() + static_cast<size_t>(y) * kBytesPerRow + x * 4;
                if (x >= 2 && y >= 2)
                {
                    const uint32_t idx = ((y - 2) * 2 + (x - 2)) * 4;
                    if (std::memcmp(px, patch + idx, 4) != 0)
                    {
                        fprintf(stderr,
                                "  WT_PARTIAL PATCH MISMATCH at (%u,%u): got (%02X,%02X,%02X,%02X), expected (%02X,%02X,%02X,%02X)\n",
                                x, y, px[0], px[1], px[2], px[3],
                                patch[idx], patch[idx + 1], patch[idx + 2], patch[idx + 3]);
                        patchOk = false;
                    }
                }
                else
                {
                    if (px[0] != 0 || px[1] != 0 || px[2] != 0 || px[3] != 0)
                    {
                        fprintf(stderr,
                                "  WT_PARTIAL CLOBBER at (%u,%u): got (%02X,%02X,%02X,%02X), expected (00,00,00,00)\n",
                                x, y, px[0], px[1], px[2], px[3]);
                        untouchedOk = false;
                    }
                }
            }
        }

        CHECK(untouchedOk, "partial queue writeTexture leaves pixels outside (2,2)..(3,3) zero");
        CHECK(patchOk, "partial queue writeTexture updates (2,2)..(3,3) accurately");
    }

    if (colorTex)
        wgpuTextureRelease(colorTex);
    if (readBuf)
        wgpuBufferRelease(readBuf);
}

static void RunDepthStencilViewsSwizzleAndWriteTextureTest(WGPUInstance instance,
                                                           WGPUAdapter adapter,
                                                           WGPUDevice device,
                                                           WGPUQueue queue)
{
    printf("\n--- 27. Depth/Stencil Aspect Views, SRV Swizzle & Queue writeTexture ---\n");

    RunDepth24Stencil8AspectViewsSubtest(instance, device, queue);
    RunTextureSwizzleReadbackSubtest(instance, adapter);
    RunQueueWriteTextureStencilAndPartialSubtest(instance, device, queue);
}

static void CheckBlueSlice(WGPUInstance instance, WGPUDevice swDev, WGPUQueue swQueue,
                           WGPUTexture tex, WGPUTextureView view, const char *wgsl);

static void RunArrayedSlice2dSwizzleSubtest(WGPUInstance instance, WGPUAdapter adapter)
{
    if (wgpuAdapterHasFeature(adapter, WGPUFeatureName_TextureComponentSwizzle) != WGPU_TRUE)
    {
        printf("  SKIP: adapter does not advertise texture-component-swizzle\n");
        return;
    }

    WGPUAdapter swAdapter = nullptr;
    WGPUDevice swDev = nullptr;
    WGPUQueue swQueue = nullptr;
    const bool created = RequestFeatureDevice(
        instance, WGPUFeatureName_TextureComponentSwizzle, swAdapter, swDev, swQueue);
    CHECK(created, "arrayed-slice swizzle device created with texture-component-swizzle");
    if (!created)
        return;

    WGPUTextureDescriptor texDesc{};
    texDesc.label = sv("smoke_slice2d_color_array");
    texDesc.usage = WGPUTextureUsage_TextureBinding | WGPUTextureUsage_CopyDst;
    texDesc.dimension = WGPUTextureDimension_2D;
    texDesc.size = {32, 32, 2};
    texDesc.format = WGPUTextureFormat_RGBA8Unorm;
    texDesc.mipLevelCount = 6;
    texDesc.sampleCount = 1;
    WGPUTexture tex = wgpuDeviceCreateTexture(swDev, &texDesc);
    CHECK(tex != nullptr, "arrayed-slice RGBA8Unorm 2-layer texture created");

    if (tex)
    {
        const uint8_t redLayer[16] = {
            255u,
            0u,
            0u,
            255u,
            255u,
            0u,
            0u,
            255u,
            255u,
            0u,
            0u,
            255u,
            255u,
            0u,
            0u,
            255u,
        };
        const uint8_t greenLayer[16] = {
            0u,
            255u,
            0u,
            255u,
            0u,
            255u,
            0u,
            255u,
            0u,
            255u,
            0u,
            255u,
            0u,
            255u,
            0u,
            255u,
        };

        WGPUTexelCopyBufferLayout layout{};
        layout.offset = 0;
        layout.bytesPerRow = 8;
        layout.rowsPerImage = 2;

        const WGPUExtent3D writeExtent{2, 2, 1};

        WGPUTexelCopyTextureInfo dst0{};
        dst0.texture = tex;
        dst0.mipLevel = 4;
        dst0.origin = {0, 0, 0};
        dst0.aspect = WGPUTextureAspect_All;
        wgpuQueueWriteTexture(swQueue, &dst0, redLayer, sizeof(redLayer), &layout, &writeExtent);

        WGPUTexelCopyTextureInfo dst1{};
        dst1.texture = tex;
        dst1.mipLevel = 4;
        dst1.origin = {0, 0, 1};
        dst1.aspect = WGPUTextureAspect_All;
        wgpuQueueWriteTexture(swQueue, &dst1, greenLayer, sizeof(greenLayer), &layout, &writeExtent);
    }

    WGPUTextureComponentSwizzleDescriptor swizzleDesc{};
    swizzleDesc.chain.sType = WGPUSType_TextureComponentSwizzleDescriptor;
    swizzleDesc.swizzle.r = WGPUComponentSwizzle_B;
    swizzleDesc.swizzle.g = WGPUComponentSwizzle_R;
    swizzleDesc.swizzle.b = WGPUComponentSwizzle_G;
    swizzleDesc.swizzle.a = WGPUComponentSwizzle_A;

    WGPUTextureViewDescriptor viewDesc{};
    viewDesc.nextInChain = &swizzleDesc.chain;
    viewDesc.label = sv("smoke_slice2d_layer1_swizzle_view");
    viewDesc.format = WGPUTextureFormat_RGBA8Unorm;
    viewDesc.dimension = WGPUTextureViewDimension_2D;
    viewDesc.aspect = WGPUTextureAspect_All;
    viewDesc.baseMipLevel = 4;
    viewDesc.mipLevelCount = 1;
    viewDesc.baseArrayLayer = 1;
    viewDesc.arrayLayerCount = 1;
    viewDesc.usage = WGPUTextureUsage_TextureBinding;
    WGPUTextureView view = tex ? wgpuTextureCreateView(tex, &viewDesc) : nullptr;
    CHECK(view != nullptr, "2D SRV view for baseArrayLayer=1 with swizzle {B, R, G, A} created");

    if (pe::RHII.GetApi() == PE_GRAPHICS_API_DX12 && view)
    {
        const auto *shadow = view->dx12SliceShadowImage;
        CHECK(shadow && shadow->GetWidth() == 2 && shadow->GetHeight() == 2 && shadow->GetMipLevels() == 1,
              "DX12 single-mip shadow allocates only mip 4");
    }

    const char *wgsl = R"(
@group(0) @binding(0) var srcTex: texture_2d<f32>;
@group(0) @binding(1) var<storage, read_write> outBuf: array<u32, 4>;

@compute @workgroup_size(1)
fn main() {
    let px = textureLoad(srcTex, vec2i(0, 0), 0);
    outBuf[0] = u32(px.r * 255.0 + 0.5);
    outBuf[1] = u32(px.g * 255.0 + 0.5);
    outBuf[2] = u32(px.b * 255.0 + 0.5);
    outBuf[3] = u32(px.a * 255.0 + 0.5);
}
)";

    CheckBlueSlice(instance, swDev, swQueue, tex, view, wgsl);

    if (view)
        wgpuTextureViewRelease(view);
    if (tex)
        wgpuTextureRelease(tex);

    wgpuDeviceDestroy(swDev);
    wgpuQueueRelease(swQueue);
    wgpuDeviceRelease(swDev);
    wgpuAdapterRelease(swAdapter);
}

static void CheckBlueSlice(WGPUInstance instance, WGPUDevice swDev, WGPUQueue swQueue,
                           WGPUTexture tex, WGPUTextureView view, const char *wgsl)
{
    WGPUShaderModule shader = CreateWgslShader(swDev, "smoke_slice2d_shader", wgsl);

    WGPUBindGroupLayoutEntry bglEntries[2] = {};
    bglEntries[0].binding = 0;
    bglEntries[0].visibility = WGPUShaderStage_Compute;
    bglEntries[0].texture.sampleType = WGPUTextureSampleType_Float;
    bglEntries[0].texture.viewDimension = WGPUTextureViewDimension_2D;

    bglEntries[1].binding = 1;
    bglEntries[1].visibility = WGPUShaderStage_Compute;
    bglEntries[1].buffer.type = WGPUBufferBindingType_Storage;
    bglEntries[1].buffer.minBindingSize = sizeof(uint32_t) * 4;

    WGPUBindGroupLayoutDescriptor bglDesc{};
    bglDesc.label = sv("smoke_slice2d_bgl");
    bglDesc.entryCount = 2;
    bglDesc.entries = bglEntries;
    WGPUBindGroupLayout bgl = wgpuDeviceCreateBindGroupLayout(swDev, &bglDesc);

    WGPUPipelineLayoutDescriptor plDesc{};
    plDesc.label = sv("smoke_slice2d_pl");
    plDesc.bindGroupLayoutCount = 1;
    plDesc.bindGroupLayouts = &bgl;
    WGPUPipelineLayout pl = bgl ? wgpuDeviceCreatePipelineLayout(swDev, &plDesc) : nullptr;

    WGPUComputePipelineDescriptor cpDesc{};
    cpDesc.label = sv("smoke_slice2d_pipe");
    cpDesc.layout = pl;
    cpDesc.compute.module = shader;
    cpDesc.compute.entryPoint = sv("main");
    WGPUComputePipeline pipeline =
        (shader && pl) ? wgpuDeviceCreateComputePipeline(swDev, &cpDesc) : nullptr;
    CHECK(pipeline != nullptr, "arrayed-slice compute pipeline created");

    WGPUBufferDescriptor storageDesc{};
    storageDesc.label = sv("smoke_slice2d_out");
    storageDesc.size = sizeof(uint32_t) * 4;
    storageDesc.usage = WGPUBufferUsage_Storage | WGPUBufferUsage_CopySrc;
    WGPUBuffer storageBuf = wgpuDeviceCreateBuffer(swDev, &storageDesc);

    WGPUBufferDescriptor readDesc{};
    readDesc.label = sv("smoke_slice2d_readback");
    readDesc.size = sizeof(uint32_t) * 4;
    readDesc.usage = WGPUBufferUsage_MapRead | WGPUBufferUsage_CopyDst;
    WGPUBuffer readBuf = wgpuDeviceCreateBuffer(swDev, &readDesc);

    WGPUBindGroupEntry bgEntries[2] = {};
    bgEntries[0].binding = 0;
    bgEntries[0].textureView = view;
    bgEntries[1].binding = 1;
    bgEntries[1].buffer = storageBuf;
    bgEntries[1].offset = 0;
    bgEntries[1].size = sizeof(uint32_t) * 4;

    WGPUBindGroupDescriptor bgDesc{};
    bgDesc.label = sv("smoke_slice2d_bg");
    bgDesc.layout = bgl;
    bgDesc.entryCount = 2;
    bgDesc.entries = bgEntries;
    WGPUBindGroup bg =
        (bgl && view && storageBuf) ? wgpuDeviceCreateBindGroup(swDev, &bgDesc) : nullptr;
    CHECK(bg != nullptr, "arrayed-slice bind group created");

    if (pipeline && bg && storageBuf && readBuf)
    {
        uint32_t got[4] = {};
        const bool mapped =
            SubmitComputeAndReadback(instance, swDev, swQueue, pipeline, bg, storageBuf, readBuf, got, sizeof(got));
        CHECK(mapped, "arrayed-slice readback mapped");
        if (mapped)
        {
            const bool match = got[0] == 0u && got[1] == 0u && got[2] == 255u && got[3] == 255u;
            if (!match)
            {
                fprintf(stderr,
                        "  SLICE2D MISMATCH: got (%u, %u, %u, %u), expected (0, 0, 255, 255)\n",
                        got[0], got[1], got[2], got[3]);
            }

            CHECK(match, "2D slice returns expected blue (0,0,255,255)");
        }
    }

    if (tex && view)
    {
        wgpuTextureDestroy(tex);
        wgpuTextureDestroy(tex);
        CHECK(!view->dx12SliceShadowImage && !view->textureBindingView,
              "destroy after readback releases native resources while the view remains live");
    }

    if (bg)
        wgpuBindGroupRelease(bg);
    if (readBuf)
        wgpuBufferRelease(readBuf);
    if (storageBuf)
        wgpuBufferRelease(storageBuf);
    if (pipeline)
        wgpuComputePipelineRelease(pipeline);
    if (pl)
        wgpuPipelineLayoutRelease(pl);
    if (bgl)
        wgpuBindGroupLayoutRelease(bgl);
    if (shader)
        wgpuShaderModuleRelease(shader);
}

static void ReadBcSlice(WGPUInstance instance, WGPUDevice device, WGPUQueue queue,
                        WGPUTexture tex, WGPUTextureView view, uint32_t baseMip)
{
    // One complete BC1 block per physical mip, red then blue (RGB565, selector zero).
    const uint64_t blocks[] = {0xf800, 0x001f};
    WGPUTexelCopyBufferLayout layout{};
    layout.bytesPerRow = 8;
    layout.rowsPerImage = 1;
    const WGPUExtent3D extent{4, 4, 1};
    WGPUTexelCopyTextureInfo dst{};
    dst.texture = tex;
    dst.origin.z = 1;
    dst.aspect = WGPUTextureAspect_All;
    for (uint32_t m = 0; m < 2; ++m)
    {
        dst.mipLevel = baseMip + m;
        wgpuQueueWriteTexture(queue, &dst, &blocks[m], sizeof(blocks[m]), &layout, &extent);
    }

    const char *wgsl = R"(
@group(0) @binding(0) var srcTex: texture_2d<f32>;
@group(0) @binding(1) var<storage, read_write> outBuf: array<u32, 4>;

@compute @workgroup_size(1)
fn main() {
    let first = textureLoad(srcTex, vec2i(0), 0);
    let last = textureLoad(srcTex, vec2i(0), 1);
    outBuf[0] = textureDimensions(srcTex, 0).x - 2u;
    outBuf[1] = textureDimensions(srcTex, 1).y - 1u;
    outBuf[2] = u32(last.b * 255.0);
    outBuf[3] = u32(first.r * 255.0);
}
)";
    CheckBlueSlice(instance, device, queue, tex, view, wgsl);
}

static void CheckBcSlice(WGPUInstance instance, WGPUDevice device, WGPUQueue queue,
                         WGPUExtent3D size, uint32_t baseMip, uint32_t topWidth,
                         uint32_t topHeight, uint32_t prefix)
{
    WGPUTextureDescriptor desc{};
    desc.size = size;
    desc.dimension = WGPUTextureDimension_2D;
    desc.format = WGPUTextureFormat_BC1RGBAUnorm;
    desc.sampleCount = 1;
    desc.mipLevelCount = baseMip + 2;
    desc.usage = WGPUTextureUsage_TextureBinding | WGPUTextureUsage_CopyDst;
    WGPUTexture tex = wgpuDeviceCreateTexture(device, &desc);

    const bool cube = size.depthOrArrayLayers == 12;
    WGPUTextureViewDescriptor vd{};
    vd.dimension = cube ? WGPUTextureViewDimension_Cube : WGPUTextureViewDimension_2D;
    vd.baseArrayLayer = cube ? 6 : 1;
    vd.arrayLayerCount = cube ? 6 : 1;
    vd.baseMipLevel = baseMip;
    vd.mipLevelCount = 2;
    WGPUTextureView view = tex ? wgpuTextureCreateView(tex, &vd) : nullptr;
    CHECK(view && view->textureBindingView, "BC1 slice native view created");

    if (view && pe::RHII.GetApi() == PE_GRAPHICS_API_DX12)
    {
        const auto *shadow = view->dx12SliceShadowImage;
        const bool extent = shadow && shadow->GetWidth() == topWidth && shadow->GetHeight() == topHeight;
        CHECK(extent && shadow->GetMipLevels() == prefix + 2, "BC1 shadow has minimal aligned top and mip prefix");
    }

    if (view && view->textureBindingView && size.width == 16)
        ReadBcSlice(instance, device, queue, tex, view, baseMip);

    if (view)
        wgpuTextureViewRelease(view);
    if (tex)
        wgpuTextureRelease(tex);
}

static void RunBcSliceTests(WGPUInstance instance, WGPUAdapter adapter)
{
    if (!wgpuAdapterHasFeature(adapter, WGPUFeatureName_TextureCompressionBC))
    {
        printf("  SKIP: adapter does not advertise texture-compression-bc\n");
        return;
    }

    WGPUAdapter bcAdapter = nullptr;
    WGPUDevice device = nullptr;
    WGPUQueue queue = nullptr;
    const bool created = RequestFeatureDevice(instance, WGPUFeatureName_TextureCompressionBC, bcAdapter, device, queue);
    CHECK(created, "BC slice device created");
    if (!created)
        return;

    CheckBcSlice(instance, device, queue, {16, 16, 2}, 3, 4, 4, 1);
    CheckBcSlice(instance, device, queue, {28, 12, 2}, 3, 12, 4, 2);
    CheckBcSlice(instance, device, queue, {28, 28, 12}, 3, 12, 12, 2);
    CheckBcSlice(instance, device, queue, {32, 16, 2}, 2, 8, 4, 0);

    wgpuDeviceDestroy(device);
    wgpuQueueRelease(queue);
    wgpuDeviceRelease(device);
    wgpuAdapterRelease(bcAdapter);
}

static void RunArrayedSlice2dStencilSubtest(WGPUInstance instance,
                                            WGPUDevice device,
                                            WGPUQueue queue)
{
    WGPUTextureDescriptor dsDesc{};
    dsDesc.label = sv("smoke_slice2d_ds24s8_array");
    dsDesc.usage = WGPUTextureUsage_TextureBinding | WGPUTextureUsage_CopyDst;
    dsDesc.dimension = WGPUTextureDimension_2D;
    dsDesc.size = {2, 2, 2};
    dsDesc.format = WGPUTextureFormat_Depth24PlusStencil8;
    dsDesc.mipLevelCount = 1;
    dsDesc.sampleCount = 1;
    WGPUTexture dsTex = wgpuDeviceCreateTexture(device, &dsDesc);
    CHECK(dsTex != nullptr, "arrayed-slice Depth24PlusStencil8 2-layer texture created");

    if (dsTex)
    {
        const uint8_t stencilLayer0[4] = {0x22u, 0x22u, 0x22u, 0x22u};
        const uint8_t stencilLayer1[4] = {0x77u, 0x77u, 0x77u, 0x77u};

        WGPUTexelCopyBufferLayout layout{};
        layout.offset = 0;
        layout.bytesPerRow = 2;
        layout.rowsPerImage = 2;

        const WGPUExtent3D writeExtent{2, 2, 1};

        WGPUTexelCopyTextureInfo dst0{};
        dst0.texture = dsTex;
        dst0.mipLevel = 0;
        dst0.origin = {0, 0, 0};
        dst0.aspect = WGPUTextureAspect_StencilOnly;
        wgpuQueueWriteTexture(queue, &dst0, stencilLayer0, sizeof(stencilLayer0), &layout, &writeExtent);

        WGPUTexelCopyTextureInfo dst1{};
        dst1.texture = dsTex;
        dst1.mipLevel = 0;
        dst1.origin = {0, 0, 1};
        dst1.aspect = WGPUTextureAspect_StencilOnly;
        wgpuQueueWriteTexture(queue, &dst1, stencilLayer1, sizeof(stencilLayer1), &layout, &writeExtent);
    }

    WGPUTextureViewDescriptor stencilViewDesc{};
    stencilViewDesc.label = sv("smoke_slice2d_layer1_stencil_view");
    stencilViewDesc.format = WGPUTextureFormat_Undefined;
    stencilViewDesc.dimension = WGPUTextureViewDimension_2D;
    stencilViewDesc.aspect = WGPUTextureAspect_StencilOnly;
    stencilViewDesc.baseMipLevel = 0;
    stencilViewDesc.mipLevelCount = 1;
    stencilViewDesc.baseArrayLayer = 1;
    stencilViewDesc.arrayLayerCount = 1;
    stencilViewDesc.usage = WGPUTextureUsage_TextureBinding;
    WGPUTextureView stencilView =
        dsTex ? wgpuTextureCreateView(dsTex, &stencilViewDesc) : nullptr;
    CHECK(stencilView != nullptr, "2D StencilOnly SRV view for baseArrayLayer=1 created");

    const char *wgsl = R"(
@group(0) @binding(0) var stencilTex: texture_2d<u32>;
@group(0) @binding(1) var<storage, read_write> outBuf: array<u32, 4>;

@compute @workgroup_size(1)
fn main() {
    let s: vec4u = textureLoad(stencilTex, vec2i(0, 0), 0);
    outBuf[0] = s.x;
}
)";

    WGPUShaderModule shader = CreateWgslShader(device, "smoke_slice2d_stencil_shader", wgsl);

    WGPUBindGroupLayoutEntry bglEntries[2] = {};
    bglEntries[0].binding = 0;
    bglEntries[0].visibility = WGPUShaderStage_Compute;
    bglEntries[0].texture.sampleType = WGPUTextureSampleType_Uint;
    bglEntries[0].texture.viewDimension = WGPUTextureViewDimension_2D;

    bglEntries[1].binding = 1;
    bglEntries[1].visibility = WGPUShaderStage_Compute;
    bglEntries[1].buffer.type = WGPUBufferBindingType_Storage;
    bglEntries[1].buffer.minBindingSize = sizeof(uint32_t) * 4;

    WGPUBindGroupLayoutDescriptor bglDesc{};
    bglDesc.label = sv("smoke_slice2d_stencil_bgl");
    bglDesc.entryCount = 2;
    bglDesc.entries = bglEntries;
    WGPUBindGroupLayout bgl = wgpuDeviceCreateBindGroupLayout(device, &bglDesc);

    WGPUPipelineLayoutDescriptor plDesc{};
    plDesc.label = sv("smoke_slice2d_stencil_pl");
    plDesc.bindGroupLayoutCount = 1;
    plDesc.bindGroupLayouts = &bgl;
    WGPUPipelineLayout pl = bgl ? wgpuDeviceCreatePipelineLayout(device, &plDesc) : nullptr;

    WGPUComputePipelineDescriptor cpDesc{};
    cpDesc.label = sv("smoke_slice2d_stencil_pipe");
    cpDesc.layout = pl;
    cpDesc.compute.module = shader;
    cpDesc.compute.entryPoint = sv("main");
    WGPUComputePipeline pipeline =
        (shader && pl) ? wgpuDeviceCreateComputePipeline(device, &cpDesc) : nullptr;
    CHECK(pipeline != nullptr, "arrayed-slice stencil compute pipeline created");

    WGPUBufferDescriptor storageDesc{};
    storageDesc.label = sv("smoke_slice2d_stencil_out");
    storageDesc.size = sizeof(uint32_t) * 4;
    storageDesc.usage = WGPUBufferUsage_Storage | WGPUBufferUsage_CopySrc;
    WGPUBuffer storageBuf = wgpuDeviceCreateBuffer(device, &storageDesc);

    WGPUBufferDescriptor readDesc{};
    readDesc.label = sv("smoke_slice2d_stencil_readback");
    readDesc.size = sizeof(uint32_t) * 4;
    readDesc.usage = WGPUBufferUsage_MapRead | WGPUBufferUsage_CopyDst;
    WGPUBuffer readBuf = wgpuDeviceCreateBuffer(device, &readDesc);

    WGPUBindGroupEntry bgEntries[2] = {};
    bgEntries[0].binding = 0;
    bgEntries[0].textureView = stencilView;
    bgEntries[1].binding = 1;
    bgEntries[1].buffer = storageBuf;
    bgEntries[1].offset = 0;
    bgEntries[1].size = sizeof(uint32_t) * 4;

    WGPUBindGroupDescriptor bgDesc{};
    bgDesc.label = sv("smoke_slice2d_stencil_bg");
    bgDesc.layout = bgl;
    bgDesc.entryCount = 2;
    bgDesc.entries = bgEntries;
    WGPUBindGroup bg =
        (bgl && stencilView && storageBuf) ? wgpuDeviceCreateBindGroup(device, &bgDesc) : nullptr;
    CHECK(bg != nullptr, "arrayed-slice stencil bind group created");

    if (pipeline && bg && storageBuf && readBuf)
    {
        uint32_t got[4] = {};
        const bool mapped =
            SubmitComputeAndReadback(instance, device, queue, pipeline, bg, storageBuf, readBuf, got, sizeof(got));
        CHECK(mapped, "arrayed-slice stencil readback mapped");
        if (mapped)
        {
            const bool match = (got[0] == 0x77u);
            if (!match)
            {
                fprintf(stderr,
                        "  SLICE2D_STENCIL MISMATCH: got 0x%02X, expected 0x77 (layer 0 was 0x22)\n",
                        got[0]);
            }

            CHECK(match, "2D StencilOnly SRV baseArrayLayer=1 reads layer 1 stencil == 0x77");
        }
    }

    if (bg)
        wgpuBindGroupRelease(bg);
    if (readBuf)
        wgpuBufferRelease(readBuf);
    if (storageBuf)
        wgpuBufferRelease(storageBuf);
    if (pipeline)
        wgpuComputePipelineRelease(pipeline);
    if (pl)
        wgpuPipelineLayoutRelease(pl);
    if (bgl)
        wgpuBindGroupLayoutRelease(bgl);
    if (shader)
        wgpuShaderModuleRelease(shader);
    if (stencilView)
        wgpuTextureViewRelease(stencilView);
    if (dsTex)
        wgpuTextureRelease(dsTex);
}

static WGPURenderPipeline CreateFullscreenRgba8Pipeline(WGPUDevice device,
                                                        WGPUPipelineLayout layout,
                                                        WGPUShaderModule shader,
                                                        const char *label,
                                                        const char *fragEntry)
{
    WGPUColorTargetState colorTarget{};
    colorTarget.format = WGPUTextureFormat_RGBA8Unorm;
    colorTarget.writeMask = WGPUColorWriteMask_All;

    WGPUFragmentState fragment{};
    fragment.module = shader;
    fragment.entryPoint = sv(fragEntry);
    fragment.targetCount = 1;
    fragment.targets = &colorTarget;

    WGPURenderPipelineDescriptor desc{};
    desc.label = sv(label);
    desc.layout = layout;
    desc.vertex.module = shader;
    desc.vertex.entryPoint = sv("vs_main");
    desc.primitive.topology = WGPUPrimitiveTopology_TriangleList;
    desc.primitive.frontFace = WGPUFrontFace_CCW;
    desc.primitive.cullMode = WGPUCullMode_None;
    desc.multisample.count = 1;
    desc.multisample.mask = 0xFFFFFFFFu;
    desc.multisample.alphaToCoverageEnabled = WGPU_FALSE;
    desc.fragment = &fragment;

    return wgpuDeviceCreateRenderPipeline(device, &desc);
}

static void RunArrayedCubeSwizzleSubtest(WGPUInstance instance, WGPUAdapter adapter)
{
    if (wgpuAdapterHasFeature(adapter, WGPUFeatureName_TextureComponentSwizzle) != WGPU_TRUE)
    {
        printf("  SKIP: adapter does not advertise texture-component-swizzle\n");
        return;
    }

    WGPUAdapter swAdapter = nullptr;
    WGPUDevice swDev = nullptr;
    WGPUQueue swQueue = nullptr;
    const bool created = RequestFeatureDevice(
        instance, WGPUFeatureName_TextureComponentSwizzle, swAdapter, swDev, swQueue);
    CHECK(created, "cube-slice swizzle device created with texture-component-swizzle");
    if (!created)
        return;

    constexpr uint32_t kDim = 4;
    constexpr uint32_t kFaceBytes = kDim * kDim * 4;

    WGPUTextureDescriptor texDesc{};
    texDesc.label = sv("smoke_cube_slice_array");
    texDesc.usage = WGPUTextureUsage_TextureBinding | WGPUTextureUsage_CopyDst;
    texDesc.dimension = WGPUTextureDimension_2D;
    texDesc.size = {4 * kDim, 4 * kDim, 12};
    texDesc.format = WGPUTextureFormat_RGBA8Unorm;
    texDesc.mipLevelCount = 5;
    texDesc.sampleCount = 1;
    WGPUTexture tex = wgpuDeviceCreateTexture(swDev, &texDesc);
    CHECK(tex != nullptr, "12-layer RGBA8Unorm 16x16 cube-slice texture created");

    if (tex)
    {
        uint8_t redFace[kFaceBytes] = {};
        uint8_t greenFace[kFaceBytes] = {};
        for (uint32_t i = 0; i < kDim * kDim; ++i)
        {
            redFace[i * 4 + 0] = 255u;
            redFace[i * 4 + 3] = 255u;
            greenFace[i * 4 + 1] = 255u;
            greenFace[i * 4 + 3] = 255u;
        }

        WGPUTexelCopyBufferLayout layout{};
        layout.offset = 0;
        layout.bytesPerRow = kDim * 4;
        layout.rowsPerImage = kDim;

        const WGPUExtent3D writeExtent{kDim, kDim, 1};
        for (uint32_t layer = 0; layer < 12; ++layer)
        {
            WGPUTexelCopyTextureInfo dst{};
            dst.texture = tex;
            dst.mipLevel = 2;
            dst.origin = {0, 0, layer};
            dst.aspect = WGPUTextureAspect_All;

            const uint8_t *facePixels = (layer < 6) ? redFace : greenFace;
            wgpuQueueWriteTexture(swQueue, &dst, facePixels, kFaceBytes, &layout, &writeExtent);
        }
    }

    WGPUTextureComponentSwizzleDescriptor swizzleDesc{};
    swizzleDesc.chain.sType = WGPUSType_TextureComponentSwizzleDescriptor;
    swizzleDesc.swizzle.r = WGPUComponentSwizzle_B;
    swizzleDesc.swizzle.g = WGPUComponentSwizzle_R;
    swizzleDesc.swizzle.b = WGPUComponentSwizzle_G;
    swizzleDesc.swizzle.a = WGPUComponentSwizzle_A;

    WGPUTextureViewDescriptor viewDesc{};
    viewDesc.nextInChain = &swizzleDesc.chain;
    viewDesc.label = sv("smoke_cube_layer6_swizzle_view");
    viewDesc.format = WGPUTextureFormat_RGBA8Unorm;
    viewDesc.dimension = WGPUTextureViewDimension_Cube;
    viewDesc.aspect = WGPUTextureAspect_All;
    viewDesc.baseMipLevel = 1;
    viewDesc.mipLevelCount = 2;
    viewDesc.baseArrayLayer = 6;
    viewDesc.arrayLayerCount = 6;
    viewDesc.usage = WGPUTextureUsage_TextureBinding;
    WGPUTextureView view = tex ? wgpuTextureCreateView(tex, &viewDesc) : nullptr;
    CHECK(view != nullptr, "Cube SRV view for baseArrayLayer=6 with swizzle {B, R, G, A} created");

    WGPUSamplerDescriptor sampDesc{};
    sampDesc.label = sv("smoke_cube_slice_sampler");
    sampDesc.addressModeU = WGPUAddressMode_ClampToEdge;
    sampDesc.addressModeV = WGPUAddressMode_ClampToEdge;
    sampDesc.addressModeW = WGPUAddressMode_ClampToEdge;
    sampDesc.magFilter = WGPUFilterMode_Nearest;
    sampDesc.minFilter = WGPUFilterMode_Nearest;
    sampDesc.mipmapFilter = WGPUMipmapFilterMode_Nearest;
    sampDesc.lodMinClamp = 0.0f;
    sampDesc.lodMaxClamp = 1.0f;
    sampDesc.maxAnisotropy = 1;
    WGPUSampler sampler = wgpuDeviceCreateSampler(swDev, &sampDesc);
    CHECK(sampler != nullptr, "cube-slice sampler created");

    const char *wgsl = R"(
@group(0) @binding(0) var cubeTex: texture_cube<f32>;
@group(0) @binding(1) var cubeSamp: sampler;
@group(0) @binding(2) var<storage, read_write> outBuf: array<u32, 4>;

@compute @workgroup_size(1)
fn main() {
    let px = textureSampleLevel(cubeTex, cubeSamp, vec3f(1.0, 0.0, 0.0), 1.0);
    outBuf[0] = u32(px.r * 255.0 + 0.5);
    outBuf[1] = u32(px.g * 255.0 + 0.5);
    outBuf[2] = u32(px.b * 255.0 + 0.5);
    outBuf[3] = u32(px.a * 255.0 + 0.5);
}
)";

    WGPUShaderModule shader = CreateWgslShader(swDev, "smoke_cube_slice_shader", wgsl);

    WGPUBindGroupLayoutEntry bglEntries[3] = {};
    bglEntries[0].binding = 0;
    bglEntries[0].visibility = WGPUShaderStage_Compute;
    bglEntries[0].texture.sampleType = WGPUTextureSampleType_Float;
    bglEntries[0].texture.viewDimension = WGPUTextureViewDimension_Cube;

    bglEntries[1].binding = 1;
    bglEntries[1].visibility = WGPUShaderStage_Compute;
    bglEntries[1].sampler.type = WGPUSamplerBindingType_Filtering;

    bglEntries[2].binding = 2;
    bglEntries[2].visibility = WGPUShaderStage_Compute;
    bglEntries[2].buffer.type = WGPUBufferBindingType_Storage;
    bglEntries[2].buffer.minBindingSize = sizeof(uint32_t) * 4;

    WGPUBindGroupLayoutDescriptor bglDesc{};
    bglDesc.label = sv("smoke_cube_slice_bgl");
    bglDesc.entryCount = 3;
    bglDesc.entries = bglEntries;
    WGPUBindGroupLayout bgl = wgpuDeviceCreateBindGroupLayout(swDev, &bglDesc);

    WGPUPipelineLayoutDescriptor plDesc{};
    plDesc.label = sv("smoke_cube_slice_pl");
    plDesc.bindGroupLayoutCount = 1;
    plDesc.bindGroupLayouts = &bgl;
    WGPUPipelineLayout pl = bgl ? wgpuDeviceCreatePipelineLayout(swDev, &plDesc) : nullptr;

    WGPUComputePipelineDescriptor cpDesc{};
    cpDesc.label = sv("smoke_cube_slice_pipe");
    cpDesc.layout = pl;
    cpDesc.compute.module = shader;
    cpDesc.compute.entryPoint = sv("main");
    WGPUComputePipeline pipeline =
        (shader && pl) ? wgpuDeviceCreateComputePipeline(swDev, &cpDesc) : nullptr;
    CHECK(pipeline != nullptr, "cube-slice swizzle compute pipeline created");

    WGPUBufferDescriptor storageDesc{};
    storageDesc.label = sv("smoke_cube_slice_out");
    storageDesc.size = sizeof(uint32_t) * 4;
    storageDesc.usage = WGPUBufferUsage_Storage | WGPUBufferUsage_CopySrc;
    WGPUBuffer storageBuf = wgpuDeviceCreateBuffer(swDev, &storageDesc);

    WGPUBufferDescriptor readDesc{};
    readDesc.label = sv("smoke_cube_slice_readback");
    readDesc.size = sizeof(uint32_t) * 4;
    readDesc.usage = WGPUBufferUsage_MapRead | WGPUBufferUsage_CopyDst;
    WGPUBuffer readBuf = wgpuDeviceCreateBuffer(swDev, &readDesc);

    WGPUBindGroupEntry bgEntries[3] = {};
    bgEntries[0].binding = 0;
    bgEntries[0].textureView = view;
    bgEntries[1].binding = 1;
    bgEntries[1].sampler = sampler;
    bgEntries[2].binding = 2;
    bgEntries[2].buffer = storageBuf;
    bgEntries[2].offset = 0;
    bgEntries[2].size = sizeof(uint32_t) * 4;

    WGPUBindGroupDescriptor bgDesc{};
    bgDesc.label = sv("smoke_cube_slice_bg");
    bgDesc.layout = bgl;
    bgDesc.entryCount = 3;
    bgDesc.entries = bgEntries;
    WGPUBindGroup bg =
        (bgl && view && sampler && storageBuf) ? wgpuDeviceCreateBindGroup(swDev, &bgDesc) : nullptr;
    CHECK(bg != nullptr, "cube-slice swizzle bind group created");

    if (pipeline && bg && storageBuf && readBuf)
    {
        uint32_t got[4] = {};
        const bool mapped =
            SubmitComputeAndReadback(instance, swDev, swQueue, pipeline, bg, storageBuf, readBuf, got, sizeof(got));
        CHECK(mapped, "cube-slice swizzle readback mapped");
        if (mapped)
        {
            const bool match = got[0] == 0u && got[1] == 0u && got[2] == 255u && got[3] == 255u;
            if (!match)
            {
                fprintf(stderr,
                        "  CUBE_SLICE_SWIZZLE MISMATCH: got (%u, %u, %u, %u), expected (0, 0, 255, 255)\n",
                        got[0], got[1], got[2], got[3]);
            }

            CHECK(match,
                  "Cube SRV baseArrayLayer=6 with {B, R, G, A} swizzle samples layers 6..11 GREEN as BLUE (0,0,255,255)");
        }
    }

    if (bg)
        wgpuBindGroupRelease(bg);
    if (readBuf)
        wgpuBufferRelease(readBuf);
    if (storageBuf)
        wgpuBufferRelease(storageBuf);
    if (pipeline)
        wgpuComputePipelineRelease(pipeline);
    if (pl)
        wgpuPipelineLayoutRelease(pl);
    if (bgl)
        wgpuBindGroupLayoutRelease(bgl);
    if (shader)
        wgpuShaderModuleRelease(shader);
    if (sampler)
        wgpuSamplerRelease(sampler);
    if (view)
        wgpuTextureViewRelease(view);
    if (tex)
        wgpuTextureRelease(tex);

    wgpuDeviceDestroy(swDev);
    wgpuQueueRelease(swQueue);
    wgpuDeviceRelease(swDev);
    wgpuAdapterRelease(swAdapter);
}

static void RunRenderPassPipelineSwitchSlice2dSubtest(WGPUInstance instance,
                                                      WGPUDevice device,
                                                      WGPUQueue queue)
{
    constexpr uint32_t kDim = 4;
    constexpr uint32_t kFaceBytes = kDim * kDim * 4;
    constexpr uint32_t kBytesPerRow = 256;
    constexpr uint64_t kReadbackSize = static_cast<uint64_t>(kDim) * kBytesPerRow;

    WGPUTextureDescriptor srcDesc{};
    srcDesc.label = sv("smoke_rp_switch_src_array");
    srcDesc.usage = WGPUTextureUsage_TextureBinding | WGPUTextureUsage_CopyDst;
    srcDesc.dimension = WGPUTextureDimension_2D;
    srcDesc.size = {kDim, kDim, 2};
    srcDesc.format = WGPUTextureFormat_RGBA8Unorm;
    srcDesc.mipLevelCount = 1;
    srcDesc.sampleCount = 1;
    WGPUTexture srcTex = wgpuDeviceCreateTexture(device, &srcDesc);
    CHECK(srcTex != nullptr, "pipeline-switch 2-layer RGBA8Unorm texture created");

    if (srcTex)
    {
        uint8_t redLayer[kFaceBytes] = {};
        uint8_t greenLayer[kFaceBytes] = {};
        for (uint32_t i = 0; i < kDim * kDim; ++i)
        {
            redLayer[i * 4 + 0] = 255u;
            redLayer[i * 4 + 3] = 255u;
            greenLayer[i * 4 + 1] = 255u;
            greenLayer[i * 4 + 3] = 255u;
        }

        WGPUTexelCopyBufferLayout layout{};
        layout.offset = 0;
        layout.bytesPerRow = kDim * 4;
        layout.rowsPerImage = kDim;

        const WGPUExtent3D writeExtent{kDim, kDim, 1};

        WGPUTexelCopyTextureInfo dst0{};
        dst0.texture = srcTex;
        dst0.mipLevel = 0;
        dst0.origin = {0, 0, 0};
        dst0.aspect = WGPUTextureAspect_All;
        wgpuQueueWriteTexture(queue, &dst0, redLayer, sizeof(redLayer), &layout, &writeExtent);

        WGPUTexelCopyTextureInfo dst1{};
        dst1.texture = srcTex;
        dst1.mipLevel = 0;
        dst1.origin = {0, 0, 1};
        dst1.aspect = WGPUTextureAspect_All;
        wgpuQueueWriteTexture(queue, &dst1, greenLayer, sizeof(greenLayer), &layout, &writeExtent);
    }

    WGPUTextureViewDescriptor sliceViewDesc{};
    sliceViewDesc.label = sv("smoke_rp_switch_slice1_view");
    sliceViewDesc.format = WGPUTextureFormat_RGBA8Unorm;
    sliceViewDesc.dimension = WGPUTextureViewDimension_2D;
    sliceViewDesc.aspect = WGPUTextureAspect_All;
    sliceViewDesc.baseMipLevel = 0;
    sliceViewDesc.mipLevelCount = 1;
    sliceViewDesc.baseArrayLayer = 1;
    sliceViewDesc.arrayLayerCount = 1;
    sliceViewDesc.usage = WGPUTextureUsage_TextureBinding;
    WGPUTextureView sliceView = srcTex ? wgpuTextureCreateView(srcTex, &sliceViewDesc) : nullptr;
    CHECK(sliceView != nullptr, "pipeline-switch 2D SRV view for baseArrayLayer=1 created");

    WGPUTextureDescriptor rtDesc{};
    rtDesc.label = sv("smoke_rp_switch_rt");
    rtDesc.usage = WGPUTextureUsage_RenderAttachment | WGPUTextureUsage_CopySrc;
    rtDesc.dimension = WGPUTextureDimension_2D;
    rtDesc.size = {kDim, kDim, 1};
    rtDesc.format = WGPUTextureFormat_RGBA8Unorm;
    rtDesc.mipLevelCount = 1;
    rtDesc.sampleCount = 1;
    WGPUTexture rtTex = wgpuDeviceCreateTexture(device, &rtDesc);
    WGPUTextureView rtView = rtTex ? wgpuTextureCreateView(rtTex, nullptr) : nullptr;
    CHECK(rtTex != nullptr && rtView != nullptr, "pipeline-switch render target and view created");

    WGPUBufferDescriptor readDesc{};
    readDesc.label = sv("smoke_rp_switch_readback");
    readDesc.size = kReadbackSize;
    readDesc.usage = WGPUBufferUsage_MapRead | WGPUBufferUsage_CopyDst;
    WGPUBuffer readBuf = wgpuDeviceCreateBuffer(device, &readDesc);

    WGPUSamplerDescriptor sampDesc{};
    sampDesc.label = sv("smoke_rp_switch_sampler");
    sampDesc.addressModeU = WGPUAddressMode_ClampToEdge;
    sampDesc.addressModeV = WGPUAddressMode_ClampToEdge;
    sampDesc.addressModeW = WGPUAddressMode_ClampToEdge;
    sampDesc.magFilter = WGPUFilterMode_Nearest;
    sampDesc.minFilter = WGPUFilterMode_Nearest;
    sampDesc.mipmapFilter = WGPUMipmapFilterMode_Nearest;
    sampDesc.lodMinClamp = 0.0f;
    sampDesc.lodMaxClamp = 1.0f;
    sampDesc.maxAnisotropy = 1;
    WGPUSampler sampler = wgpuDeviceCreateSampler(device, &sampDesc);

    WGPUBindGroupLayoutDescriptor bgl0Desc{};
    bgl0Desc.label = sv("smoke_rp_switch_bgl0");
    bgl0Desc.entryCount = 0;
    bgl0Desc.entries = nullptr;
    WGPUBindGroupLayout bgl0 = wgpuDeviceCreateBindGroupLayout(device, &bgl0Desc);

    WGPUBindGroupLayoutEntry bgl1Entries[2] = {};
    bgl1Entries[0].binding = 0;
    bgl1Entries[0].visibility = WGPUShaderStage_Fragment;
    bgl1Entries[0].texture.sampleType = WGPUTextureSampleType_Float;
    bgl1Entries[0].texture.viewDimension = WGPUTextureViewDimension_2D;

    bgl1Entries[1].binding = 1;
    bgl1Entries[1].visibility = WGPUShaderStage_Fragment;
    bgl1Entries[1].sampler.type = WGPUSamplerBindingType_Filtering;

    WGPUBindGroupLayoutDescriptor bgl1Desc{};
    bgl1Desc.label = sv("smoke_rp_switch_bgl1");
    bgl1Desc.entryCount = 2;
    bgl1Desc.entries = bgl1Entries;
    WGPUBindGroupLayout bgl1 = wgpuDeviceCreateBindGroupLayout(device, &bgl1Desc);

    WGPUPipelineLayoutDescriptor plADesc{};
    plADesc.label = sv("smoke_rp_switch_plA");
    plADesc.bindGroupLayoutCount = 1;
    plADesc.bindGroupLayouts = &bgl0;
    WGPUPipelineLayout plA = bgl0 ? wgpuDeviceCreatePipelineLayout(device, &plADesc) : nullptr;

    WGPUBindGroupLayout bglsB[2] = {bgl0, bgl1};
    WGPUPipelineLayoutDescriptor plBDesc{};
    plBDesc.label = sv("smoke_rp_switch_plB");
    plBDesc.bindGroupLayoutCount = 2;
    plBDesc.bindGroupLayouts = bglsB;
    WGPUPipelineLayout plB =
        (bgl0 && bgl1) ? wgpuDeviceCreatePipelineLayout(device, &plBDesc) : nullptr;

    const char *wgslA = R"(
@vertex fn vs_main(@builtin(vertex_index) idx: u32) -> @builtin(position) vec4f {
    var pos = array<vec2f, 3>(
        vec2f(-1.0, -1.0),
        vec2f(3.0, -1.0),
        vec2f(-1.0, 3.0),
    );
    return vec4f(pos[idx], 0.0, 1.0);
}

@fragment fn fs_red() -> @location(0) vec4f {
    return vec4f(1.0, 0.0, 0.0, 1.0);
}
)";

    const char *wgslB = R"(
@group(1) @binding(0) var srcTex: texture_2d<f32>;
@group(1) @binding(1) var srcSamp: sampler;

@vertex fn vs_main(@builtin(vertex_index) idx: u32) -> @builtin(position) vec4f {
    var pos = array<vec2f, 3>(
        vec2f(-1.0, -1.0),
        vec2f(3.0, -1.0),
        vec2f(-1.0, 3.0),
    );
    return vec4f(pos[idx], 0.0, 1.0);
}

@fragment fn fs_sample() -> @location(0) vec4f {
    return textureSampleLevel(srcTex, srcSamp, vec2f(0.5, 0.5), 0.0);
}
)";

    WGPUShaderModule shaderA = CreateWgslShader(device, "smoke_rp_switch_shaderA", wgslA);
    WGPUShaderModule shaderB = CreateWgslShader(device, "smoke_rp_switch_shaderB", wgslB);

    WGPURenderPipeline pipelineA =
        (plA && shaderA)
            ? CreateFullscreenRgba8Pipeline(device, plA, shaderA, "smoke_rp_switch_pipeA", "fs_red")
            : nullptr;
    WGPURenderPipeline pipelineB =
        (plB && shaderB)
            ? CreateFullscreenRgba8Pipeline(device, plB, shaderB, "smoke_rp_switch_pipeB", "fs_sample")
            : nullptr;
    CHECK(pipelineA != nullptr && pipelineB != nullptr,
          "pipeline-switch render pipelines A ([BGL0]) and B ([BGL0, BGL1]) created");

    WGPUBindGroupDescriptor bg0Desc{};
    bg0Desc.label = sv("smoke_rp_switch_bg0");
    bg0Desc.layout = bgl0;
    bg0Desc.entryCount = 0;
    bg0Desc.entries = nullptr;
    WGPUBindGroup bg0 = bgl0 ? wgpuDeviceCreateBindGroup(device, &bg0Desc) : nullptr;

    WGPUBindGroupEntry bg1Entries[2] = {};
    bg1Entries[0].binding = 0;
    bg1Entries[0].textureView = sliceView;
    bg1Entries[1].binding = 1;
    bg1Entries[1].sampler = sampler;

    WGPUBindGroupDescriptor bg1Desc{};
    bg1Desc.label = sv("smoke_rp_switch_bg1");
    bg1Desc.layout = bgl1;
    bg1Desc.entryCount = 2;
    bg1Desc.entries = bg1Entries;
    WGPUBindGroup bg1 =
        (bgl1 && sliceView && sampler) ? wgpuDeviceCreateBindGroup(device, &bg1Desc) : nullptr;
    CHECK(bg0 != nullptr && bg1 != nullptr, "pipeline-switch bind groups 0 and 1 created");

    if (rtView && readBuf && pipelineA && pipelineB && bg0 && bg1)
    {
        WGPUCommandEncoder enc = wgpuDeviceCreateCommandEncoder(device, nullptr);

        WGPURenderPassColorAttachment colorAtt{};
        colorAtt.view = rtView;
        colorAtt.depthSlice = WGPU_DEPTH_SLICE_UNDEFINED;
        colorAtt.loadOp = WGPULoadOp_Clear;
        colorAtt.storeOp = WGPUStoreOp_Store;
        colorAtt.clearValue = {0.0, 0.0, 0.0, 1.0};

        WGPURenderPassDescriptor rpDesc{};
        rpDesc.label = sv("smoke_rp_switch_pass");
        rpDesc.colorAttachmentCount = 1;
        rpDesc.colorAttachments = &colorAtt;

        WGPURenderPassEncoder pass =
            enc ? wgpuCommandEncoderBeginRenderPass(enc, &rpDesc) : nullptr;
        if (pass)
        {
            wgpuRenderPassEncoderSetBindGroup(pass, 0, bg0, 0, nullptr);
            wgpuRenderPassEncoderSetBindGroup(pass, 1, bg1, 0, nullptr);
            wgpuRenderPassEncoderSetPipeline(pass, pipelineA);
            wgpuRenderPassEncoderDraw(pass, 3, 1, 0, 0);
            wgpuRenderPassEncoderSetPipeline(pass, pipelineB);
            wgpuRenderPassEncoderDraw(pass, 3, 1, 0, 0);
            wgpuRenderPassEncoderEnd(pass);
            wgpuRenderPassEncoderRelease(pass);
        }

        if (enc)
        {
            WGPUTexelCopyTextureInfo copySrc{};
            copySrc.texture = rtTex;
            copySrc.mipLevel = 0;
            copySrc.origin = {0, 0, 0};
            copySrc.aspect = WGPUTextureAspect_All;

            WGPUTexelCopyBufferInfo copyDst{};
            copyDst.buffer = readBuf;
            copyDst.layout.offset = 0;
            copyDst.layout.bytesPerRow = kBytesPerRow;
            copyDst.layout.rowsPerImage = kDim;

            const WGPUExtent3D extent{kDim, kDim, 1};
            wgpuCommandEncoderCopyTextureToBuffer(enc, &copySrc, &copyDst, &extent);

            WGPUCommandBuffer cmd = wgpuCommandEncoderFinish(enc, nullptr);
            if (cmd)
            {
                wgpuQueueSubmit(queue, 1, &cmd);
                wgpuCommandBufferRelease(cmd);
            }

            wgpuCommandEncoderRelease(enc);
        }

        std::vector<uint8_t> pixels(static_cast<size_t>(kReadbackSize), 0u);
        const bool mapped = ReadbackBuffer(instance, readBuf, pixels.data(), pixels.size());
        CHECK(mapped, "pipeline-switch render target readback mapped");

        if (mapped)
        {
            const uint8_t *px = pixels.data() + static_cast<size_t>(2) * kBytesPerRow + 2 * 4;
            const bool isGreen = px[0] == 0u && px[1] == 255u && px[2] == 0u && px[3] == 255u;
            if (!isGreen)
            {
                fprintf(stderr,
                        "  RP_SWITCH_SLICE2D MISMATCH at (2,2): got (%u, %u, %u, %u), expected (0, 255, 0, 255)\n",
                        px[0], px[1], px[2], px[3]);
            }

            CHECK(isGreen,
                  "render-pass pipeline switch activates pre-bound group 1 2D slice SRV and draws GREEN (0,255,0,255)");
        }
    }

    if (bg1)
        wgpuBindGroupRelease(bg1);
    if (bg0)
        wgpuBindGroupRelease(bg0);
    if (pipelineB)
        wgpuRenderPipelineRelease(pipelineB);
    if (pipelineA)
        wgpuRenderPipelineRelease(pipelineA);
    if (shaderB)
        wgpuShaderModuleRelease(shaderB);
    if (shaderA)
        wgpuShaderModuleRelease(shaderA);
    if (plB)
        wgpuPipelineLayoutRelease(plB);
    if (plA)
        wgpuPipelineLayoutRelease(plA);
    if (bgl1)
        wgpuBindGroupLayoutRelease(bgl1);
    if (bgl0)
        wgpuBindGroupLayoutRelease(bgl0);
    if (sampler)
        wgpuSamplerRelease(sampler);
    if (readBuf)
        wgpuBufferRelease(readBuf);
    if (rtView)
        wgpuTextureViewRelease(rtView);
    if (rtTex)
        wgpuTextureRelease(rtTex);
    if (sliceView)
        wgpuTextureViewRelease(sliceView);
    if (srcTex)
        wgpuTextureRelease(srcTex);
}

static void CheckRgba8PixelAt(const std::vector<uint8_t> &pixels,
                              size_t sliceOffset,
                              uint32_t bytesPerRow,
                              uint32_t x,
                              uint32_t y,
                              uint8_t expR,
                              uint8_t expG,
                              uint8_t expB,
                              uint8_t expA,
                              const char *tag,
                              const char *checkMsg)
{
    const uint8_t *px = pixels.data() + sliceOffset + static_cast<size_t>(y) * bytesPerRow + x * 4u;
    const bool rgbMatch = px[0] == expR && px[1] == expG && px[2] == expB;
    const bool match = rgbMatch && px[3] == expA;
    if (!match)
    {
        fprintf(stderr,
                "  %s MISMATCH at (%u,%u): got (%u, %u, %u, %u), expected (%u, %u, %u, %u)\n",
                tag,
                x,
                y,
                px[0],
                px[1],
                px[2],
                px[3],
                expR,
                expG,
                expB,
                expA);
    }

    CHECK(match, checkMsg);
}

static void EncodeDiscardedSliceBundleOcclusionPasses(WGPUDevice device,
                                                      WGPUQueue queue,
                                                      WGPUTextureView attView,
                                                      WGPUTexture rtTex,
                                                      WGPUTextureView rtView,
                                                      WGPUQuerySet occlusionQs,
                                                      WGPURenderBundle bundle,
                                                      WGPUBuffer queryResolveBuf,
                                                      WGPUBuffer queryReadBuf,
                                                      WGPUBuffer readBuf,
                                                      uint32_t dim,
                                                      uint32_t bytesPerRow)
{
    WGPUCommandEncoder enc = wgpuDeviceCreateCommandEncoder(device, nullptr);
    if (!enc)
        return;

    WGPURenderPassColorAttachment discardAtt{};
    discardAtt.view = attView;
    discardAtt.depthSlice = WGPU_DEPTH_SLICE_UNDEFINED;
    discardAtt.loadOp = WGPULoadOp_Clear;
    discardAtt.storeOp = WGPUStoreOp_Discard;
    discardAtt.clearValue = {1.0, 0.0, 0.0, 1.0};

    WGPURenderPassDescriptor pass1Desc{};
    pass1Desc.label = sv("smoke_discard_slice_pass1");
    pass1Desc.colorAttachmentCount = 1;
    pass1Desc.colorAttachments = &discardAtt;

    WGPURenderPassEncoder pass1 = wgpuCommandEncoderBeginRenderPass(enc, &pass1Desc);
    if (pass1)
    {
        wgpuRenderPassEncoderEnd(pass1);
        wgpuRenderPassEncoderRelease(pass1);
    }

    WGPURenderPassColorAttachment rtAtt{};
    rtAtt.view = rtView;
    rtAtt.depthSlice = WGPU_DEPTH_SLICE_UNDEFINED;
    rtAtt.loadOp = WGPULoadOp_Clear;
    rtAtt.storeOp = WGPUStoreOp_Store;
    rtAtt.clearValue = {0.0, 0.0, 1.0, 1.0};

    WGPURenderPassDescriptor pass2Desc{};
    pass2Desc.label = sv("smoke_discard_slice_pass2");
    pass2Desc.colorAttachmentCount = 1;
    pass2Desc.colorAttachments = &rtAtt;
    pass2Desc.occlusionQuerySet = occlusionQs;

    WGPURenderPassEncoder pass2 = wgpuCommandEncoderBeginRenderPass(enc, &pass2Desc);
    if (pass2)
    {
        wgpuRenderPassEncoderBeginOcclusionQuery(pass2, 0);
        wgpuRenderPassEncoderExecuteBundles(pass2, 1, &bundle);
        wgpuRenderPassEncoderEndOcclusionQuery(pass2);
        wgpuRenderPassEncoderEnd(pass2);
        wgpuRenderPassEncoderRelease(pass2);
    }

    wgpuCommandEncoderResolveQuerySet(enc, occlusionQs, 0, 1, queryResolveBuf, 0);
    wgpuCommandEncoderCopyBufferToBuffer(
        enc, queryResolveBuf, 0, queryReadBuf, 0, sizeof(uint64_t));

    WGPUTexelCopyTextureInfo copySrc{};
    copySrc.texture = rtTex;
    copySrc.mipLevel = 0;
    copySrc.origin = {0, 0, 0};
    copySrc.aspect = WGPUTextureAspect_All;

    WGPUTexelCopyBufferInfo copyDst{};
    copyDst.buffer = readBuf;
    copyDst.layout.offset = 0;
    copyDst.layout.bytesPerRow = bytesPerRow;
    copyDst.layout.rowsPerImage = dim;

    const WGPUExtent3D extent{dim, dim, 1};
    wgpuCommandEncoderCopyTextureToBuffer(enc, &copySrc, &copyDst, &extent);

    WGPUCommandBuffer cmd = wgpuCommandEncoderFinish(enc, nullptr);
    if (cmd)
    {
        wgpuQueueSubmit(queue, 1, &cmd);
        wgpuCommandBufferRelease(cmd);
    }

    wgpuCommandEncoderRelease(enc);
}

static WGPURenderBundle RecordFullscreenSample2dBundle(WGPUDevice device,
                                                       WGPURenderPipeline pipeline,
                                                       WGPUBindGroup bg)
{
    if (!pipeline || !bg)
        return nullptr;

    const WGPUTextureFormat colorFormat = WGPUTextureFormat_RGBA8Unorm;
    WGPURenderBundleEncoderDescriptor rbeDesc{};
    rbeDesc.label = sv("smoke_discard_slice_rbe");
    rbeDesc.colorFormatCount = 1;
    rbeDesc.colorFormats = &colorFormat;
    rbeDesc.depthStencilFormat = WGPUTextureFormat_Undefined;
    rbeDesc.sampleCount = 1;
    rbeDesc.depthReadOnly = WGPU_FALSE;
    rbeDesc.stencilReadOnly = WGPU_FALSE;

    WGPURenderBundleEncoder rbe = wgpuDeviceCreateRenderBundleEncoder(device, &rbeDesc);
    if (!rbe)
        return nullptr;

    wgpuRenderBundleEncoderSetPipeline(rbe, pipeline);
    wgpuRenderBundleEncoderSetBindGroup(rbe, 0, bg, 0, nullptr);
    wgpuRenderBundleEncoderDraw(rbe, 3, 1, 0, 0);

    WGPURenderBundle bundle = wgpuRenderBundleEncoderFinish(rbe, nullptr);
    wgpuRenderBundleEncoderRelease(rbe);
    return bundle;
}

static void RunDiscardedSliceBundleOcclusionSubtest(WGPUInstance instance,
                                                    WGPUDevice device,
                                                    WGPUQueue queue)
{
    constexpr uint32_t kDim = 4;
    constexpr uint32_t kBytesPerRow = 256;
    constexpr uint64_t kReadbackSize = static_cast<uint64_t>(kDim) * kBytesPerRow;

    WGPUTextureDescriptor srcDesc{};
    srcDesc.label = sv("smoke_discard_slice_src_array");
    srcDesc.usage = WGPUTextureUsage_RenderAttachment |
                    WGPUTextureUsage_TextureBinding |
                    WGPUTextureUsage_CopyDst;
    srcDesc.dimension = WGPUTextureDimension_2D;
    srcDesc.size = {kDim, kDim, 2};
    srcDesc.format = WGPUTextureFormat_RGBA8Unorm;
    srcDesc.mipLevelCount = 1;
    srcDesc.sampleCount = 1;
    WGPUTexture srcTex = wgpuDeviceCreateTexture(device, &srcDesc);
    CHECK(srcTex != nullptr, "discarded-slice 2-layer RGBA8Unorm texture created");

    WGPUTextureViewDescriptor attViewDesc{};
    attViewDesc.label = sv("smoke_discard_slice_layer1_att");
    attViewDesc.format = WGPUTextureFormat_RGBA8Unorm;
    attViewDesc.dimension = WGPUTextureViewDimension_2D;
    attViewDesc.aspect = WGPUTextureAspect_All;
    attViewDesc.baseMipLevel = 0;
    attViewDesc.mipLevelCount = 1;
    attViewDesc.baseArrayLayer = 1;
    attViewDesc.arrayLayerCount = 1;
    attViewDesc.usage = WGPUTextureUsage_RenderAttachment;
    WGPUTextureView attView = srcTex ? wgpuTextureCreateView(srcTex, &attViewDesc) : nullptr;

    // Create the sampled 2D slice view before pass 1 so pass 1's storeOp=Discard leaves
    // layer 1 uninitialized when pass 2 replays the bundle inside an occlusion query.
    WGPUTextureViewDescriptor sliceViewDesc{};
    sliceViewDesc.label = sv("smoke_discard_slice_layer1_srv");
    sliceViewDesc.format = WGPUTextureFormat_RGBA8Unorm;
    sliceViewDesc.dimension = WGPUTextureViewDimension_2D;
    sliceViewDesc.aspect = WGPUTextureAspect_All;
    sliceViewDesc.baseMipLevel = 0;
    sliceViewDesc.mipLevelCount = 1;
    sliceViewDesc.baseArrayLayer = 1;
    sliceViewDesc.arrayLayerCount = 1;
    sliceViewDesc.usage = WGPUTextureUsage_TextureBinding;
    WGPUTextureView sliceView = srcTex ? wgpuTextureCreateView(srcTex, &sliceViewDesc) : nullptr;
    CHECK(attView != nullptr && sliceView != nullptr,
          "discarded-slice layer 1 attachment and 2D SRV views created");

    WGPUTextureDescriptor rtDesc{};
    rtDesc.label = sv("smoke_discard_slice_rt");
    rtDesc.usage = WGPUTextureUsage_RenderAttachment | WGPUTextureUsage_CopySrc;
    rtDesc.dimension = WGPUTextureDimension_2D;
    rtDesc.size = {kDim, kDim, 1};
    rtDesc.format = WGPUTextureFormat_RGBA8Unorm;
    rtDesc.mipLevelCount = 1;
    rtDesc.sampleCount = 1;
    WGPUTexture rtTex = wgpuDeviceCreateTexture(device, &rtDesc);
    WGPUTextureView rtView = rtTex ? wgpuTextureCreateView(rtTex, nullptr) : nullptr;

    WGPUBufferDescriptor readDesc{};
    readDesc.label = sv("smoke_discard_slice_readback");
    readDesc.size = kReadbackSize;
    readDesc.usage = WGPUBufferUsage_MapRead | WGPUBufferUsage_CopyDst;
    WGPUBuffer readBuf = wgpuDeviceCreateBuffer(device, &readDesc);

    WGPUQuerySetDescriptor qsDesc{};
    qsDesc.label = sv("smoke_discard_slice_oqs");
    qsDesc.type = WGPUQueryType_Occlusion;
    qsDesc.count = 1;
    WGPUQuerySet occlusionQs = wgpuDeviceCreateQuerySet(device, &qsDesc);

    WGPUBufferDescriptor resolveDesc{};
    resolveDesc.label = sv("smoke_discard_slice_query_resolve");
    resolveDesc.size = sizeof(uint64_t);
    resolveDesc.usage = WGPUBufferUsage_QueryResolve | WGPUBufferUsage_CopySrc;
    WGPUBuffer queryResolveBuf = wgpuDeviceCreateBuffer(device, &resolveDesc);

    WGPUBufferDescriptor queryReadDesc{};
    queryReadDesc.label = sv("smoke_discard_slice_query_readback");
    queryReadDesc.size = sizeof(uint64_t);
    queryReadDesc.usage = WGPUBufferUsage_MapRead | WGPUBufferUsage_CopyDst;
    WGPUBuffer queryReadBuf = wgpuDeviceCreateBuffer(device, &queryReadDesc);

    const bool targetsReady = rtTex != nullptr && rtView != nullptr;
    const bool queryReady =
        occlusionQs != nullptr &&
        queryResolveBuf != nullptr &&
        queryReadBuf != nullptr;
    const bool queryAndReadReady = readBuf != nullptr && queryReady;
    CHECK(targetsReady && queryAndReadReady,
          "discarded-slice render target, readback buffers, and occlusion query set created");

    WGPUSamplerDescriptor sampDesc{};
    sampDesc.label = sv("smoke_discard_slice_sampler");
    sampDesc.addressModeU = WGPUAddressMode_ClampToEdge;
    sampDesc.addressModeV = WGPUAddressMode_ClampToEdge;
    sampDesc.addressModeW = WGPUAddressMode_ClampToEdge;
    sampDesc.magFilter = WGPUFilterMode_Nearest;
    sampDesc.minFilter = WGPUFilterMode_Nearest;
    sampDesc.mipmapFilter = WGPUMipmapFilterMode_Nearest;
    sampDesc.lodMinClamp = 0.0f;
    sampDesc.lodMaxClamp = 1.0f;
    sampDesc.maxAnisotropy = 1;
    WGPUSampler sampler = wgpuDeviceCreateSampler(device, &sampDesc);

    WGPUBindGroupLayoutEntry bglEntries[2] = {};
    bglEntries[0].binding = 0;
    bglEntries[0].visibility = WGPUShaderStage_Fragment;
    bglEntries[0].texture.sampleType = WGPUTextureSampleType_Float;
    bglEntries[0].texture.viewDimension = WGPUTextureViewDimension_2D;
    bglEntries[1].binding = 1;
    bglEntries[1].visibility = WGPUShaderStage_Fragment;
    bglEntries[1].sampler.type = WGPUSamplerBindingType_Filtering;

    WGPUBindGroupLayoutDescriptor bglDesc{};
    bglDesc.label = sv("smoke_discard_slice_bgl");
    bglDesc.entryCount = 2;
    bglDesc.entries = bglEntries;
    WGPUBindGroupLayout bgl = wgpuDeviceCreateBindGroupLayout(device, &bglDesc);

    WGPUPipelineLayoutDescriptor plDesc{};
    plDesc.label = sv("smoke_discard_slice_pl");
    plDesc.bindGroupLayoutCount = 1;
    plDesc.bindGroupLayouts = &bgl;
    WGPUPipelineLayout pl = bgl ? wgpuDeviceCreatePipelineLayout(device, &plDesc) : nullptr;

    const char *wgsl = R"(
@group(0) @binding(0) var srcTex: texture_2d<f32>;
@group(0) @binding(1) var srcSamp: sampler;

@vertex fn vs_main(@builtin(vertex_index) idx: u32) -> @builtin(position) vec4f {
    var pos = array<vec2f, 3>(
        vec2f(-1.0, -1.0),
        vec2f(3.0, -1.0),
        vec2f(-1.0, 3.0),
    );
    return vec4f(pos[idx], 0.0, 1.0);
}

@fragment fn fs_sample() -> @location(0) vec4f {
    return textureSampleLevel(srcTex, srcSamp, vec2f(0.5, 0.5), 0.0);
}
)";

    WGPUShaderModule shader = CreateWgslShader(device, "smoke_discard_slice_shader", wgsl);
    WGPURenderPipeline pipeline =
        (pl && shader)
            ? CreateFullscreenRgba8Pipeline(device, pl, shader, "smoke_discard_slice_pipe", "fs_sample")
            : nullptr;

    WGPUBindGroupEntry bgEntries[2] = {};
    bgEntries[0].binding = 0;
    bgEntries[0].textureView = sliceView;
    bgEntries[1].binding = 1;
    bgEntries[1].sampler = sampler;

    WGPUBindGroupDescriptor bgDesc{};
    bgDesc.label = sv("smoke_discard_slice_bg");
    bgDesc.layout = bgl;
    bgDesc.entryCount = 2;
    bgDesc.entries = bgEntries;
    WGPUBindGroup bg =
        (bgl && sliceView && sampler) ? wgpuDeviceCreateBindGroup(device, &bgDesc) : nullptr;

    WGPURenderBundle bundle = RecordFullscreenSample2dBundle(device, pipeline, bg);
    CHECK(pipeline != nullptr && bg != nullptr && bundle != nullptr,
          "discarded-slice pipeline, bind group, and render bundle created");

    const bool passResourcesReady = attView != nullptr && targetsReady && queryAndReadReady;
    const bool execReady = passResourcesReady && bundle != nullptr;
    if (execReady)
    {
        EncodeDiscardedSliceBundleOcclusionPasses(device,
                                                  queue,
                                                  attView,
                                                  rtTex,
                                                  rtView,
                                                  occlusionQs,
                                                  bundle,
                                                  queryResolveBuf,
                                                  queryReadBuf,
                                                  readBuf,
                                                  kDim,
                                                  kBytesPerRow);

        std::vector<uint8_t> pixels(static_cast<size_t>(kReadbackSize), 0xFFu);
        const bool mapped = ReadbackBuffer(instance, readBuf, pixels.data(), pixels.size());
        CHECK(mapped, "discarded-slice bundle+occlusion render target readback mapped");

        if (mapped)
        {
            CheckRgba8PixelAt(
                pixels,
                0u,
                kBytesPerRow,
                2u,
                2u,
                0u,
                0u,
                0u,
                0u,
                "DISCARD_SLICE_BUNDLE_OQ",
                "discarded layer 1 sampled via 2D slice SRV inside RenderBundle + occlusion query reads (0,0,0,0)");
        }

        uint64_t queryResult = 0u;
        const bool queryMapped =
            ReadbackBuffer(instance, queryReadBuf, &queryResult, sizeof(queryResult));
        CHECK(queryMapped, "Section 28E: discarded-slice bundle occlusion query readback mapped");

        if (queryMapped)
        {
            const bool queryPassed = queryResult > 0u;
            if (!queryPassed)
            {
                fprintf(stderr,
                        "  DISCARD_SLICE_BUNDLE_OQ QUERY MISMATCH: got %llu, expected > 0\n",
                        static_cast<unsigned long long>(queryResult));
            }

            CHECK(queryPassed,
                  "Section 28E: discarded-slice bundle occlusion query resolved > 0 samples");
        }
    }

    if (bundle)
        wgpuRenderBundleRelease(bundle);
    if (bg)
        wgpuBindGroupRelease(bg);
    if (pipeline)
        wgpuRenderPipelineRelease(pipeline);
    if (shader)
        wgpuShaderModuleRelease(shader);
    if (pl)
        wgpuPipelineLayoutRelease(pl);
    if (bgl)
        wgpuBindGroupLayoutRelease(bgl);
    if (sampler)
        wgpuSamplerRelease(sampler);
    if (queryReadBuf)
        wgpuBufferRelease(queryReadBuf);
    if (queryResolveBuf)
        wgpuBufferRelease(queryResolveBuf);
    if (occlusionQs)
        wgpuQuerySetRelease(occlusionQs);
    if (readBuf)
        wgpuBufferRelease(readBuf);
    if (rtView)
        wgpuTextureViewRelease(rtView);
    if (rtTex)
        wgpuTextureRelease(rtTex);
    if (sliceView)
        wgpuTextureViewRelease(sliceView);
    if (attView)
        wgpuTextureViewRelease(attView);
    if (srcTex)
        wgpuTextureRelease(srcTex);
}

struct DirectBindSlicePipelines
{
    WGPUSampler sampler = nullptr;
    WGPUBindGroupLayout bgl0 = nullptr;
    WGPUBindGroupLayout bgl1 = nullptr;
    WGPUPipelineLayout plA = nullptr;
    WGPUPipelineLayout plB = nullptr;
    WGPUShaderModule shaderA = nullptr;
    WGPUShaderModule shaderB = nullptr;
    WGPURenderPipeline pipelineA = nullptr;
    WGPURenderPipeline pipelineB = nullptr;
    WGPUBindGroup bg0 = nullptr;
    WGPUBindGroup bg1 = nullptr;
};

static void ReleaseDirectBindSlicePipelines(DirectBindSlicePipelines &p)
{
    if (p.bg1)
        wgpuBindGroupRelease(p.bg1);
    if (p.bg0)
        wgpuBindGroupRelease(p.bg0);
    if (p.pipelineB)
        wgpuRenderPipelineRelease(p.pipelineB);
    if (p.pipelineA)
        wgpuRenderPipelineRelease(p.pipelineA);
    if (p.shaderB)
        wgpuShaderModuleRelease(p.shaderB);
    if (p.shaderA)
        wgpuShaderModuleRelease(p.shaderA);
    if (p.plB)
        wgpuPipelineLayoutRelease(p.plB);
    if (p.plA)
        wgpuPipelineLayoutRelease(p.plA);
    if (p.bgl1)
        wgpuBindGroupLayoutRelease(p.bgl1);
    if (p.bgl0)
        wgpuBindGroupLayoutRelease(p.bgl0);
    if (p.sampler)
        wgpuSamplerRelease(p.sampler);
}

static void CreateDirectBindSliceLayouts(WGPUDevice device, DirectBindSlicePipelines &p)
{
    WGPUSamplerDescriptor sampDesc{};
    sampDesc.label = sv("smoke_discard_direct_sampler");
    sampDesc.addressModeU = WGPUAddressMode_ClampToEdge;
    sampDesc.addressModeV = WGPUAddressMode_ClampToEdge;
    sampDesc.addressModeW = WGPUAddressMode_ClampToEdge;
    sampDesc.magFilter = WGPUFilterMode_Nearest;
    sampDesc.minFilter = WGPUFilterMode_Nearest;
    sampDesc.mipmapFilter = WGPUMipmapFilterMode_Nearest;
    sampDesc.lodMinClamp = 0.0f;
    sampDesc.lodMaxClamp = 1.0f;
    sampDesc.maxAnisotropy = 1;
    p.sampler = wgpuDeviceCreateSampler(device, &sampDesc);

    WGPUBindGroupLayoutDescriptor bgl0Desc{};
    bgl0Desc.label = sv("smoke_discard_direct_bgl0");
    bgl0Desc.entryCount = 0;
    bgl0Desc.entries = nullptr;
    p.bgl0 = wgpuDeviceCreateBindGroupLayout(device, &bgl0Desc);

    WGPUBindGroupLayoutEntry bgl1Entries[2] = {};
    bgl1Entries[0].binding = 0;
    bgl1Entries[0].visibility = WGPUShaderStage_Fragment;
    bgl1Entries[0].texture.sampleType = WGPUTextureSampleType_Float;
    bgl1Entries[0].texture.viewDimension = WGPUTextureViewDimension_2D;

    bgl1Entries[1].binding = 1;
    bgl1Entries[1].visibility = WGPUShaderStage_Fragment;
    bgl1Entries[1].sampler.type = WGPUSamplerBindingType_Filtering;

    WGPUBindGroupLayoutDescriptor bgl1Desc{};
    bgl1Desc.label = sv("smoke_discard_direct_bgl1");
    bgl1Desc.entryCount = 2;
    bgl1Desc.entries = bgl1Entries;
    p.bgl1 = wgpuDeviceCreateBindGroupLayout(device, &bgl1Desc);

    WGPUPipelineLayoutDescriptor plADesc{};
    plADesc.label = sv("smoke_discard_direct_plA");
    plADesc.bindGroupLayoutCount = 1;
    plADesc.bindGroupLayouts = &p.bgl0;
    p.plA = p.bgl0 ? wgpuDeviceCreatePipelineLayout(device, &plADesc) : nullptr;

    WGPUBindGroupLayout bglsB[2] = {p.bgl0, p.bgl1};
    WGPUPipelineLayoutDescriptor plBDesc{};
    plBDesc.label = sv("smoke_discard_direct_plB");
    plBDesc.bindGroupLayoutCount = 2;
    plBDesc.bindGroupLayouts = bglsB;
    p.plB = (p.bgl0 && p.bgl1) ? wgpuDeviceCreatePipelineLayout(device, &plBDesc) : nullptr;
}

static DirectBindSlicePipelines CreateDirectBindSlicePipelines(WGPUDevice device,
                                                               WGPUTextureView sliceView)
{
    DirectBindSlicePipelines p{};
    CreateDirectBindSliceLayouts(device, p);

    const char *wgslA = R"(
@vertex fn vs_main(@builtin(vertex_index) idx: u32) -> @builtin(position) vec4f {
    var pos = array<vec2f, 3>(
        vec2f(-1.0, -1.0),
        vec2f(3.0, -1.0),
        vec2f(-1.0, 3.0),
    );
    return vec4f(pos[idx], 0.0, 1.0);
}

@fragment fn fs_red() -> @location(0) vec4f {
    return vec4f(1.0, 0.0, 0.0, 1.0);
}
)";

    const char *wgslB = R"(
@group(1) @binding(0) var srcTex: texture_2d<f32>;
@group(1) @binding(1) var srcSamp: sampler;

@vertex fn vs_main(@builtin(vertex_index) idx: u32) -> @builtin(position) vec4f {
    var pos = array<vec2f, 3>(
        vec2f(-1.0, -1.0),
        vec2f(3.0, -1.0),
        vec2f(-1.0, 3.0),
    );
    return vec4f(pos[idx], 0.0, 1.0);
}

@fragment fn fs_sample() -> @location(0) vec4f {
    return textureSampleLevel(srcTex, srcSamp, vec2f(0.5, 0.5), 0.0);
}
)";

    p.shaderA = CreateWgslShader(device, "smoke_discard_direct_shaderA", wgslA);
    p.shaderB = CreateWgslShader(device, "smoke_discard_direct_shaderB", wgslB);

    p.pipelineA =
        (p.plA && p.shaderA)
            ? CreateFullscreenRgba8Pipeline(
                  device, p.plA, p.shaderA, "smoke_discard_direct_pipeA", "fs_red")
            : nullptr;
    p.pipelineB =
        (p.plB && p.shaderB)
            ? CreateFullscreenRgba8Pipeline(
                  device, p.plB, p.shaderB, "smoke_discard_direct_pipeB", "fs_sample")
            : nullptr;

    WGPUBindGroupDescriptor bg0Desc{};
    bg0Desc.label = sv("smoke_discard_direct_bg0");
    bg0Desc.layout = p.bgl0;
    bg0Desc.entryCount = 0;
    bg0Desc.entries = nullptr;
    p.bg0 = p.bgl0 ? wgpuDeviceCreateBindGroup(device, &bg0Desc) : nullptr;

    WGPUBindGroupEntry bg1Entries[2] = {};
    bg1Entries[0].binding = 0;
    bg1Entries[0].textureView = sliceView;
    bg1Entries[1].binding = 1;
    bg1Entries[1].sampler = p.sampler;

    WGPUBindGroupDescriptor bg1Desc{};
    bg1Desc.label = sv("smoke_discard_direct_bg1");
    bg1Desc.layout = p.bgl1;
    bg1Desc.entryCount = 2;
    bg1Desc.entries = bg1Entries;
    const bool bg1InputsReady = p.bgl1 != nullptr && sliceView != nullptr && p.sampler != nullptr;
    p.bg1 = bg1InputsReady ? wgpuDeviceCreateBindGroup(device, &bg1Desc) : nullptr;

    return p;
}

static void EncodeDiscardedSliceDirectBindOcclusionPasses(WGPUDevice device,
                                                          WGPUQueue queue,
                                                          WGPUTextureView attView,
                                                          WGPUTexture rtTex,
                                                          WGPUTextureView rtView,
                                                          WGPUQuerySet occlusionQs,
                                                          const DirectBindSlicePipelines &p,
                                                          WGPUBuffer queryResolveBuf,
                                                          WGPUBuffer queryReadBuf,
                                                          WGPUBuffer pixelReadBuf,
                                                          uint32_t dim,
                                                          uint32_t bytesPerRow)
{
    WGPUCommandEncoder enc = wgpuDeviceCreateCommandEncoder(device, nullptr);
    if (!enc)
        return;

    WGPURenderPassColorAttachment discardAtt{};
    discardAtt.view = attView;
    discardAtt.depthSlice = WGPU_DEPTH_SLICE_UNDEFINED;
    discardAtt.loadOp = WGPULoadOp_Clear;
    discardAtt.storeOp = WGPUStoreOp_Discard;
    discardAtt.clearValue = {1.0, 0.0, 0.0, 1.0};

    WGPURenderPassDescriptor pass1Desc{};
    pass1Desc.label = sv("smoke_discard_direct_pass1");
    pass1Desc.colorAttachmentCount = 1;
    pass1Desc.colorAttachments = &discardAtt;

    WGPURenderPassEncoder pass1 = wgpuCommandEncoderBeginRenderPass(enc, &pass1Desc);
    if (pass1)
    {
        wgpuRenderPassEncoderEnd(pass1);
        wgpuRenderPassEncoderRelease(pass1);
    }

    WGPURenderPassColorAttachment rtAtt{};
    rtAtt.view = rtView;
    rtAtt.depthSlice = WGPU_DEPTH_SLICE_UNDEFINED;
    rtAtt.loadOp = WGPULoadOp_Clear;
    rtAtt.storeOp = WGPUStoreOp_Store;
    rtAtt.clearValue = {0.0, 0.0, 1.0, 1.0};

    WGPURenderPassDescriptor pass2Desc{};
    pass2Desc.label = sv("smoke_discard_direct_pass2");
    pass2Desc.colorAttachmentCount = 1;
    pass2Desc.colorAttachments = &rtAtt;
    pass2Desc.occlusionQuerySet = occlusionQs;

    WGPURenderPassEncoder pass2 = wgpuCommandEncoderBeginRenderPass(enc, &pass2Desc);
    if (pass2)
    {
        wgpuRenderPassEncoderSetPipeline(pass2, p.pipelineA);
        wgpuRenderPassEncoderSetBindGroup(pass2, 0, p.bg0, 0, nullptr);
        wgpuRenderPassEncoderBeginOcclusionQuery(pass2, 0);
        wgpuRenderPassEncoderSetPipeline(pass2, p.pipelineB);
        wgpuRenderPassEncoderSetBindGroup(pass2, 1, p.bg1, 0, nullptr);
        wgpuRenderPassEncoderDraw(pass2, 3, 1, 0, 0);
        wgpuRenderPassEncoderEndOcclusionQuery(pass2);
        wgpuRenderPassEncoderEnd(pass2);
        wgpuRenderPassEncoderRelease(pass2);
    }

    wgpuCommandEncoderResolveQuerySet(enc, occlusionQs, 0, 1, queryResolveBuf, 0);
    wgpuCommandEncoderCopyBufferToBuffer(
        enc, queryResolveBuf, 0, queryReadBuf, 0, sizeof(uint64_t));

    WGPUTexelCopyTextureInfo copySrc{};
    copySrc.texture = rtTex;
    copySrc.mipLevel = 0;
    copySrc.origin = {0, 0, 0};
    copySrc.aspect = WGPUTextureAspect_All;

    WGPUTexelCopyBufferInfo copyDst{};
    copyDst.buffer = pixelReadBuf;
    copyDst.layout.offset = 0;
    copyDst.layout.bytesPerRow = bytesPerRow;
    copyDst.layout.rowsPerImage = dim;

    const WGPUExtent3D extent{dim, dim, 1};
    wgpuCommandEncoderCopyTextureToBuffer(enc, &copySrc, &copyDst, &extent);

    WGPUCommandBuffer cmd = wgpuCommandEncoderFinish(enc, nullptr);
    if (cmd)
    {
        wgpuQueueSubmit(queue, 1, &cmd);
        wgpuCommandBufferRelease(cmd);
    }

    wgpuCommandEncoderRelease(enc);
}

static void VerifyDiscardedSliceDirectBindReadback(WGPUInstance instance,
                                                   WGPUBuffer pixelReadBuf,
                                                   WGPUBuffer queryReadBuf,
                                                   uint32_t dim,
                                                   uint32_t bytesPerRow)
{
    const size_t readbackSize = static_cast<size_t>(dim) * bytesPerRow;
    std::vector<uint8_t> pixels(readbackSize, 0xFFu);
    const bool pixelsMapped = ReadbackBuffer(instance, pixelReadBuf, pixels.data(), pixels.size());
    CHECK(pixelsMapped, "discarded-slice direct-bind+occlusion pixel readback mapped");

    if (pixelsMapped)
    {
        CheckRgba8PixelAt(
            pixels,
            0u,
            bytesPerRow,
            2u,
            2u,
            0u,
            0u,
            0u,
            0u,
            "DISCARD_SLICE_DIRECT_OQ",
            "discarded layer 1 direct-bound inside occlusion query reads (0,0,0,0)");
    }

    uint64_t queryResult = 0u;
    const bool queryMapped =
        ReadbackBuffer(instance, queryReadBuf, &queryResult, sizeof(queryResult));
    CHECK(queryMapped, "discarded-slice direct-bind occlusion query readback mapped");

    if (queryMapped)
    {
        const bool queryPassed = queryResult > 0u;
        if (!queryPassed)
        {
            fprintf(stderr,
                    "  DISCARD_SLICE_DIRECT_OQ QUERY MISMATCH: got %llu, expected > 0\n",
                    static_cast<unsigned long long>(queryResult));
        }

        CHECK(queryPassed,
              "occlusion query survives mid-query direct-bind discarded-slice split (> 0)");
    }
}

static void RunDiscardedSliceDirectBindOcclusionSubtest(WGPUInstance instance,
                                                        WGPUDevice device,
                                                        WGPUQueue queue)
{
    constexpr uint32_t kDim = 4;
    constexpr uint32_t kBytesPerRow = 256;
    constexpr uint64_t kReadbackSize = static_cast<uint64_t>(kDim) * kBytesPerRow;

    WGPUTextureDescriptor srcDesc{};
    srcDesc.label = sv("smoke_discard_direct_src_array");
    srcDesc.usage = WGPUTextureUsage_RenderAttachment |
                    WGPUTextureUsage_TextureBinding |
                    WGPUTextureUsage_CopyDst;
    srcDesc.dimension = WGPUTextureDimension_2D;
    srcDesc.size = {kDim, kDim, 2};
    srcDesc.format = WGPUTextureFormat_RGBA8Unorm;
    srcDesc.mipLevelCount = 1;
    srcDesc.sampleCount = 1;
    WGPUTexture srcTex = wgpuDeviceCreateTexture(device, &srcDesc);
    CHECK(srcTex != nullptr, "discarded-slice direct-bind 2-layer RGBA8Unorm texture created");

    WGPUTextureViewDescriptor attViewDesc{};
    attViewDesc.label = sv("smoke_discard_direct_layer1_att");
    attViewDesc.format = WGPUTextureFormat_RGBA8Unorm;
    attViewDesc.dimension = WGPUTextureViewDimension_2D;
    attViewDesc.aspect = WGPUTextureAspect_All;
    attViewDesc.baseMipLevel = 0;
    attViewDesc.mipLevelCount = 1;
    attViewDesc.baseArrayLayer = 1;
    attViewDesc.arrayLayerCount = 1;
    attViewDesc.usage = WGPUTextureUsage_RenderAttachment;
    WGPUTextureView attView = srcTex ? wgpuTextureCreateView(srcTex, &attViewDesc) : nullptr;

    // Create views and bind groups before pass 1 so pass 1's storeOp=Discard leaves
    // layer 1 uninitialized when pass 2 direct-binds group 1 mid-occlusion-query.
    WGPUTextureViewDescriptor sliceViewDesc{};
    sliceViewDesc.label = sv("smoke_discard_direct_layer1_srv");
    sliceViewDesc.format = WGPUTextureFormat_RGBA8Unorm;
    sliceViewDesc.dimension = WGPUTextureViewDimension_2D;
    sliceViewDesc.aspect = WGPUTextureAspect_All;
    sliceViewDesc.baseMipLevel = 0;
    sliceViewDesc.mipLevelCount = 1;
    sliceViewDesc.baseArrayLayer = 1;
    sliceViewDesc.arrayLayerCount = 1;
    sliceViewDesc.usage = WGPUTextureUsage_TextureBinding;
    WGPUTextureView sliceView = srcTex ? wgpuTextureCreateView(srcTex, &sliceViewDesc) : nullptr;
    const bool viewsReady = attView != nullptr && sliceView != nullptr;
    CHECK(viewsReady, "discarded-slice direct-bind layer 1 attachment and 2D SRV views created");

    DirectBindSlicePipelines pipes = CreateDirectBindSlicePipelines(device, sliceView);
    const bool pipesReady = pipes.pipelineA != nullptr && pipes.pipelineB != nullptr;
    const bool bgsReady = pipes.bg0 != nullptr && pipes.bg1 != nullptr;
    CHECK(pipesReady && bgsReady,
          "discarded-slice direct-bind pipelines A/B and bind groups 0/1 created");

    WGPUTextureDescriptor rtDesc{};
    rtDesc.label = sv("smoke_discard_direct_rt");
    rtDesc.usage = WGPUTextureUsage_RenderAttachment | WGPUTextureUsage_CopySrc;
    rtDesc.dimension = WGPUTextureDimension_2D;
    rtDesc.size = {kDim, kDim, 1};
    rtDesc.format = WGPUTextureFormat_RGBA8Unorm;
    rtDesc.mipLevelCount = 1;
    rtDesc.sampleCount = 1;
    WGPUTexture rtTex = wgpuDeviceCreateTexture(device, &rtDesc);
    WGPUTextureView rtView = rtTex ? wgpuTextureCreateView(rtTex, nullptr) : nullptr;

    WGPUQuerySetDescriptor qsDesc{};
    qsDesc.label = sv("smoke_discard_direct_oqs");
    qsDesc.type = WGPUQueryType_Occlusion;
    qsDesc.count = 1;
    WGPUQuerySet occlusionQs = wgpuDeviceCreateQuerySet(device, &qsDesc);

    WGPUBufferDescriptor resolveDesc{};
    resolveDesc.label = sv("smoke_discard_direct_query_resolve");
    resolveDesc.size = sizeof(uint64_t);
    resolveDesc.usage = WGPUBufferUsage_QueryResolve | WGPUBufferUsage_CopySrc;
    WGPUBuffer queryResolveBuf = wgpuDeviceCreateBuffer(device, &resolveDesc);

    WGPUBufferDescriptor queryReadDesc{};
    queryReadDesc.label = sv("smoke_discard_direct_query_readback");
    queryReadDesc.size = sizeof(uint64_t);
    queryReadDesc.usage = WGPUBufferUsage_MapRead | WGPUBufferUsage_CopyDst;
    WGPUBuffer queryReadBuf = wgpuDeviceCreateBuffer(device, &queryReadDesc);

    WGPUBufferDescriptor pixelReadDesc{};
    pixelReadDesc.label = sv("smoke_discard_direct_pixel_readback");
    pixelReadDesc.size = kReadbackSize;
    pixelReadDesc.usage = WGPUBufferUsage_MapRead | WGPUBufferUsage_CopyDst;
    WGPUBuffer pixelReadBuf = wgpuDeviceCreateBuffer(device, &pixelReadDesc);

    const bool targetsReady = rtTex != nullptr && rtView != nullptr;
    const bool queryReady =
        occlusionQs != nullptr && queryResolveBuf != nullptr && queryReadBuf != nullptr;
    const bool outputsReady = targetsReady && queryReady && pixelReadBuf != nullptr;
    CHECK(outputsReady,
          "discarded-slice direct-bind target, occlusion query set, and readback buffers created");

    const bool rigReady = viewsReady && pipesReady && bgsReady;
    if (rigReady && outputsReady)
    {
        EncodeDiscardedSliceDirectBindOcclusionPasses(device,
                                                      queue,
                                                      attView,
                                                      rtTex,
                                                      rtView,
                                                      occlusionQs,
                                                      pipes,
                                                      queryResolveBuf,
                                                      queryReadBuf,
                                                      pixelReadBuf,
                                                      kDim,
                                                      kBytesPerRow);

        VerifyDiscardedSliceDirectBindReadback(
            instance, pixelReadBuf, queryReadBuf, kDim, kBytesPerRow);
    }

    ReleaseDirectBindSlicePipelines(pipes);
    if (pixelReadBuf)
        wgpuBufferRelease(pixelReadBuf);
    if (queryReadBuf)
        wgpuBufferRelease(queryReadBuf);
    if (queryResolveBuf)
        wgpuBufferRelease(queryResolveBuf);
    if (occlusionQs)
        wgpuQuerySetRelease(occlusionQs);
    if (rtView)
        wgpuTextureViewRelease(rtView);
    if (rtTex)
        wgpuTextureRelease(rtTex);
    if (sliceView)
        wgpuTextureViewRelease(sliceView);
    if (attView)
        wgpuTextureViewRelease(attView);
    if (srcTex)
        wgpuTextureRelease(srcTex);
}

enum class SiblingSliceShadowMode
{
    MidPassSetBindGroup,
    MidPassExecuteBundles,
    BundleFirstExecuteBundles
};

static void UploadActiveRtvSiblingSliceLayers(WGPUQueue queue, WGPUTexture arrayTex, uint32_t dim)
{
    const size_t layerBytes = static_cast<size_t>(dim) * dim * 4u;
    std::vector<uint8_t> redLayer(layerBytes, 0u);
    std::vector<uint8_t> greenLayer(layerBytes, 0u);
    for (uint32_t i = 0; i < dim * dim; ++i)
    {
        redLayer[static_cast<size_t>(i) * 4u + 0u] = 255u;
        redLayer[static_cast<size_t>(i) * 4u + 3u] = 255u;
        greenLayer[static_cast<size_t>(i) * 4u + 1u] = 255u;
        greenLayer[static_cast<size_t>(i) * 4u + 3u] = 255u;
    }

    WGPUTexelCopyBufferLayout layout{};
    layout.offset = 0;
    layout.bytesPerRow = dim * 4u;
    layout.rowsPerImage = dim;

    const WGPUExtent3D writeExtent{dim, dim, 1};

    WGPUTexelCopyTextureInfo dst0{};
    dst0.texture = arrayTex;
    dst0.mipLevel = 0;
    dst0.origin = {0, 0, 0};
    dst0.aspect = WGPUTextureAspect_All;
    wgpuQueueWriteTexture(queue, &dst0, redLayer.data(), redLayer.size(), &layout, &writeExtent);

    WGPUTexelCopyTextureInfo dst1{};
    dst1.texture = arrayTex;
    dst1.mipLevel = 0;
    dst1.origin = {0, 0, 1};
    dst1.aspect = WGPUTextureAspect_All;
    wgpuQueueWriteTexture(
        queue, &dst1, greenLayer.data(), greenLayer.size(), &layout, &writeExtent);
}

static WGPURenderBundle RecordDirectBindSliceBundle(WGPUDevice device,
                                                    const DirectBindSlicePipelines &pipes)
{
    if (!pipes.pipelineB || !pipes.bg0 || !pipes.bg1)
        return nullptr;

    const WGPUTextureFormat colorFormat = WGPUTextureFormat_RGBA8Unorm;
    WGPURenderBundleEncoderDescriptor rbeDesc{};
    rbeDesc.label = sv("smoke_active_rtv_sibling_rbe");
    rbeDesc.colorFormatCount = 1;
    rbeDesc.colorFormats = &colorFormat;
    rbeDesc.depthStencilFormat = WGPUTextureFormat_Undefined;
    rbeDesc.sampleCount = 1;
    rbeDesc.depthReadOnly = WGPU_FALSE;
    rbeDesc.stencilReadOnly = WGPU_FALSE;

    WGPURenderBundleEncoder rbe = wgpuDeviceCreateRenderBundleEncoder(device, &rbeDesc);
    if (!rbe)
        return nullptr;

    wgpuRenderBundleEncoderSetPipeline(rbe, pipes.pipelineB);
    wgpuRenderBundleEncoderSetBindGroup(rbe, 0, pipes.bg0, 0, nullptr);
    wgpuRenderBundleEncoderSetBindGroup(rbe, 1, pipes.bg1, 0, nullptr);
    wgpuRenderBundleEncoderDraw(rbe, 3, 1, 0, 0);

    WGPURenderBundle bundle = wgpuRenderBundleEncoderFinish(rbe, nullptr);
    wgpuRenderBundleEncoderRelease(rbe);
    return bundle;
}

static void EncodeActiveRtvSiblingSliceShadowPass(WGPUDevice device,
                                                  WGPUQueue queue,
                                                  WGPUTexture arrayTex,
                                                  WGPUTextureView layer0RtvView,
                                                  const DirectBindSlicePipelines &pipes,
                                                  WGPURenderBundle bundle,
                                                  WGPUBuffer readBuf,
                                                  uint32_t dim,
                                                  uint32_t bytesPerRow,
                                                  SiblingSliceShadowMode mode)
{
    UploadActiveRtvSiblingSliceLayers(queue, arrayTex, dim);

    WGPUCommandEncoder enc = wgpuDeviceCreateCommandEncoder(device, nullptr);
    if (!enc)
        return;

    WGPURenderPassColorAttachment colorAtt{};
    colorAtt.view = layer0RtvView;
    colorAtt.depthSlice = WGPU_DEPTH_SLICE_UNDEFINED;
    colorAtt.loadOp = WGPULoadOp_Clear;
    colorAtt.storeOp = WGPUStoreOp_Store;
    colorAtt.clearValue = {0.0, 0.0, 1.0, 1.0};

    WGPURenderPassDescriptor rpDesc{};
    rpDesc.label = sv("smoke_active_rtv_sibling_slice_pass");
    rpDesc.colorAttachmentCount = 1;
    rpDesc.colorAttachments = &colorAtt;

    WGPURenderPassEncoder pass = wgpuCommandEncoderBeginRenderPass(enc, &rpDesc);
    if (pass)
    {
        if (mode != SiblingSliceShadowMode::BundleFirstExecuteBundles)
        {
            wgpuRenderPassEncoderSetPipeline(pass, pipes.pipelineA);
            wgpuRenderPassEncoderSetBindGroup(pass, 0, pipes.bg0, 0, nullptr);
            wgpuRenderPassEncoderDraw(pass, 3, 1, 0, 0);
        }

        if (mode == SiblingSliceShadowMode::MidPassSetBindGroup)
        {
            wgpuRenderPassEncoderSetPipeline(pass, pipes.pipelineB);
            wgpuRenderPassEncoderSetBindGroup(pass, 1, pipes.bg1, 0, nullptr);
            wgpuRenderPassEncoderDraw(pass, 3, 1, 0, 0);
        }
        else
        {
            wgpuRenderPassEncoderExecuteBundles(pass, 1, &bundle);
        }

        wgpuRenderPassEncoderEnd(pass);
        wgpuRenderPassEncoderRelease(pass);
    }

    WGPUTexelCopyTextureInfo copySrc{};
    copySrc.texture = arrayTex;
    copySrc.mipLevel = 0;
    copySrc.origin = {0, 0, 0};
    copySrc.aspect = WGPUTextureAspect_All;

    WGPUTexelCopyBufferInfo copyDst{};
    copyDst.buffer = readBuf;
    copyDst.layout.offset = 0;
    copyDst.layout.bytesPerRow = bytesPerRow;
    copyDst.layout.rowsPerImage = dim;

    const WGPUExtent3D extent{dim, dim, 1};
    wgpuCommandEncoderCopyTextureToBuffer(enc, &copySrc, &copyDst, &extent);

    WGPUCommandBuffer cmd = wgpuCommandEncoderFinish(enc, nullptr);
    if (cmd)
    {
        wgpuQueueSubmit(queue, 1, &cmd);
        wgpuCommandBufferRelease(cmd);
    }

    wgpuCommandEncoderRelease(enc);
}

static void RunActiveRtvSiblingSliceShadowCases(WGPUInstance instance,
                                                WGPUDevice device,
                                                WGPUQueue queue,
                                                WGPUTexture arrayTex,
                                                WGPUTextureView layer0RtvView,
                                                const DirectBindSlicePipelines &pipes,
                                                WGPURenderBundle bundle,
                                                WGPUBuffer readBuf,
                                                uint32_t dim,
                                                uint32_t bytesPerRow)
{
    struct CaseSpec
    {
        SiblingSliceShadowMode mode;
        const char *tag;
        const char *mapMsg;
        const char *pixelMsg;
    };

    const CaseSpec cases[] = {
        {
            SiblingSliceShadowMode::MidPassSetBindGroup,
            "ACTIVE_RTV_SIBLING_SETBG",
            "active-RTV mid-pass setBindGroup sibling-slice readback mapped",
            "active RTV layer 0 + mid-pass setBindGroup sampling sibling layer 1 writes GREEN (0,255,0,255)",
        },
        {
            SiblingSliceShadowMode::MidPassExecuteBundles,
            "ACTIVE_RTV_SIBLING_BUNDLE_MID",
            "active-RTV mid-pass executeBundles sibling-slice readback mapped",
            "active RTV layer 0 + mid-pass executeBundles sampling sibling layer 1 writes GREEN (0,255,0,255)",
        },
        {
            SiblingSliceShadowMode::BundleFirstExecuteBundles,
            "ACTIVE_RTV_SIBLING_BUNDLE_FIRST",
            "active-RTV bundle-first executeBundles sibling-slice readback mapped",
            "active RTV layer 0 + bundle-first executeBundles sampling sibling layer 1 writes GREEN (0,255,0,255)",
        },
    };

    const size_t readbackSize = static_cast<size_t>(dim) * bytesPerRow;
    for (const CaseSpec &c : cases)
    {
        EncodeActiveRtvSiblingSliceShadowPass(
            device, queue, arrayTex, layer0RtvView, pipes, bundle, readBuf, dim, bytesPerRow, c.mode);

        std::vector<uint8_t> pixels(readbackSize, 0u);
        const bool mapped = ReadbackBuffer(instance, readBuf, pixels.data(), pixels.size());
        CHECK(mapped, c.mapMsg);

        if (mapped)
        {
            CheckRgba8PixelAt(
                pixels, 0u, bytesPerRow, 0u, 0u, 0u, 255u, 0u, 255u, c.tag, c.pixelMsg);
        }
    }
}

static void RunActiveRtvSiblingSliceShadowSubtest(WGPUInstance instance,
                                                  WGPUDevice device,
                                                  WGPUQueue queue)
{
    constexpr uint32_t kDim = 4;
    constexpr uint32_t kBytesPerRow = 256;
    constexpr uint64_t kReadbackSize = static_cast<uint64_t>(kDim) * kBytesPerRow;

    WGPUTextureDescriptor arrayDesc{};
    arrayDesc.label = sv("smoke_active_rtv_sibling_array");
    arrayDesc.usage = WGPUTextureUsage_TextureBinding |
                      WGPUTextureUsage_RenderAttachment |
                      WGPUTextureUsage_CopySrc |
                      WGPUTextureUsage_CopyDst;
    arrayDesc.dimension = WGPUTextureDimension_2D;
    arrayDesc.size = {kDim, kDim, 2};
    arrayDesc.format = WGPUTextureFormat_RGBA8Unorm;
    arrayDesc.mipLevelCount = 1;
    arrayDesc.sampleCount = 1;
    WGPUTexture arrayTex = wgpuDeviceCreateTexture(device, &arrayDesc);
    CHECK(arrayTex != nullptr, "active-RTV sibling-slice 2-layer RGBA8Unorm texture created");

    WGPUTextureViewDescriptor layer0Desc{};
    layer0Desc.label = sv("smoke_active_rtv_layer0");
    layer0Desc.format = WGPUTextureFormat_RGBA8Unorm;
    layer0Desc.dimension = WGPUTextureViewDimension_2D;
    layer0Desc.aspect = WGPUTextureAspect_All;
    layer0Desc.baseMipLevel = 0;
    layer0Desc.mipLevelCount = 1;
    layer0Desc.baseArrayLayer = 0;
    layer0Desc.arrayLayerCount = 1;
    layer0Desc.usage = WGPUTextureUsage_RenderAttachment;
    WGPUTextureView layer0RtvView =
        arrayTex ? wgpuTextureCreateView(arrayTex, &layer0Desc) : nullptr;

    WGPUTextureViewDescriptor layer1Desc{};
    layer1Desc.label = sv("smoke_active_rtv_layer1_srv");
    layer1Desc.format = WGPUTextureFormat_RGBA8Unorm;
    layer1Desc.dimension = WGPUTextureViewDimension_2D;
    layer1Desc.aspect = WGPUTextureAspect_All;
    layer1Desc.baseMipLevel = 0;
    layer1Desc.mipLevelCount = 1;
    layer1Desc.baseArrayLayer = 1;
    layer1Desc.arrayLayerCount = 1;
    layer1Desc.usage = WGPUTextureUsage_TextureBinding;
    WGPUTextureView layer1SampleView =
        arrayTex ? wgpuTextureCreateView(arrayTex, &layer1Desc) : nullptr;
    const bool viewsReady = layer0RtvView != nullptr && layer1SampleView != nullptr;
    CHECK(viewsReady, "active-RTV layer 0 RTV and layer 1 2D SRV views created");

    DirectBindSlicePipelines pipes = CreateDirectBindSlicePipelines(device, layer1SampleView);
    WGPURenderBundle bundle = RecordDirectBindSliceBundle(device, pipes);

    WGPUBufferDescriptor readDesc{};
    readDesc.label = sv("smoke_active_rtv_sibling_readback");
    readDesc.size = kReadbackSize;
    readDesc.usage = WGPUBufferUsage_MapRead | WGPUBufferUsage_CopyDst;
    WGPUBuffer readBuf = wgpuDeviceCreateBuffer(device, &readDesc);

    const bool pipesReady = pipes.pipelineA != nullptr && pipes.pipelineB != nullptr;
    const bool bgsReady = pipes.bg0 != nullptr && pipes.bg1 != nullptr;
    const bool rigReady = viewsReady && pipesReady && bgsReady;
    const bool execReady = rigReady && bundle != nullptr && readBuf != nullptr;
    CHECK(execReady,
          "active-RTV sibling-slice pipelines, bind groups, render bundle, and readback buffer created");

    if (execReady)
    {
        RunActiveRtvSiblingSliceShadowCases(instance,
                                            device,
                                            queue,
                                            arrayTex,
                                            layer0RtvView,
                                            pipes,
                                            bundle,
                                            readBuf,
                                            kDim,
                                            kBytesPerRow);
    }

    if (bundle)
        wgpuRenderBundleRelease(bundle);
    ReleaseDirectBindSlicePipelines(pipes);
    if (readBuf)
        wgpuBufferRelease(readBuf);
    if (layer1SampleView)
        wgpuTextureViewRelease(layer1SampleView);
    if (layer0RtvView)
        wgpuTextureViewRelease(layer0RtvView);
    if (arrayTex)
        wgpuTextureRelease(arrayTex);
}

static void RunArrayedSlice2dSrvTests(WGPUInstance instance,
                                      WGPUAdapter adapter,
                                      WGPUDevice device,
                                      WGPUQueue queue)
{
    printf("\n--- 28. Arrayed-Slice 2D & Cube SRVs (baseArrayLayer > 0) & Pipeline Switch ---\n");

    RunBcSliceTests(instance, adapter);
    RunArrayedSlice2dSwizzleSubtest(instance, adapter);
    RunArrayedSlice2dStencilSubtest(instance, device, queue);
    RunArrayedCubeSwizzleSubtest(instance, adapter);
    RunRenderPassPipelineSwitchSlice2dSubtest(instance, device, queue);
    RunDiscardedSliceBundleOcclusionSubtest(instance, device, queue);
    RunDiscardedSliceDirectBindOcclusionSubtest(instance, device, queue);
    RunActiveRtvSiblingSliceShadowSubtest(instance, device, queue);
}

static void EncodeIndirectFirstInstanceOcclusionBatch(WGPUDevice device,
                                                      WGPUQueue queue,
                                                      WGPUTexture rtTex,
                                                      WGPUTextureView rtView,
                                                      WGPURenderPipeline greenPipeline,
                                                      WGPURenderPipeline redPipeline,
                                                      WGPUBuffer indirectBuf,
                                                      WGPUBuffer indexBuf,
                                                      uint64_t indexBufSize,
                                                      WGPURenderBundle bundle,
                                                      WGPUQuerySet occlusionQs,
                                                      WGPUBuffer queryResolveBuf,
                                                      WGPUBuffer queryReadBuf,
                                                      WGPUBuffer pixelReadBuf,
                                                      uint32_t dim,
                                                      uint32_t bytesPerRow)
{
    constexpr uint64_t kOffsetDrawFirstInst1 = 0;
    constexpr uint64_t kOffsetDrawFirstInst0 = 16;
    constexpr uint64_t kOffsetDrawIndexedFirstInst1 = 32;
    constexpr uint32_t kQueryCount = 4;
    const uint64_t kReadbackSize = static_cast<uint64_t>(dim) * bytesPerRow;
    const uint64_t kQueryBufSize = static_cast<uint64_t>(kQueryCount) * sizeof(uint64_t);

    WGPUCommandEncoder enc = wgpuDeviceCreateCommandEncoder(device, nullptr);
    if (!enc)
        return;

    auto recordOcclusionPass = [&](uint32_t queryIndex, auto &&drawFn)
    {
        WGPURenderPassColorAttachment colorAtt{};
        colorAtt.view = rtView;
        colorAtt.depthSlice = WGPU_DEPTH_SLICE_UNDEFINED;
        colorAtt.loadOp = WGPULoadOp_Clear;
        colorAtt.storeOp = WGPUStoreOp_Store;
        colorAtt.clearValue = {0.0, 0.0, 1.0, 1.0};

        WGPURenderPassDescriptor rpDesc{};
        rpDesc.label = sv("smoke_ifi_oq_pass");
        rpDesc.colorAttachmentCount = 1;
        rpDesc.colorAttachments = &colorAtt;
        rpDesc.occlusionQuerySet = occlusionQs;

        WGPURenderPassEncoder pass = wgpuCommandEncoderBeginRenderPass(enc, &rpDesc);
        if (pass)
        {
            wgpuRenderPassEncoderBeginOcclusionQuery(pass, queryIndex);
            drawFn(pass);
            wgpuRenderPassEncoderEndOcclusionQuery(pass);
            wgpuRenderPassEncoderEnd(pass);
            wgpuRenderPassEncoderRelease(pass);
        }

        WGPUTexelCopyTextureInfo copySrc{};
        copySrc.texture = rtTex;
        copySrc.mipLevel = 0;
        copySrc.origin = {0, 0, 0};
        copySrc.aspect = WGPUTextureAspect_All;

        WGPUTexelCopyBufferInfo copyDst{};
        copyDst.buffer = pixelReadBuf;
        copyDst.layout.offset = static_cast<uint64_t>(queryIndex) * kReadbackSize;
        copyDst.layout.bytesPerRow = bytesPerRow;
        copyDst.layout.rowsPerImage = dim;

        const WGPUExtent3D extent{dim, dim, 1};
        wgpuCommandEncoderCopyTextureToBuffer(enc, &copySrc, &copyDst, &extent);
    };

    recordOcclusionPass(
        0u,
        [&](WGPURenderPassEncoder pass)
        {
            wgpuRenderPassEncoderSetPipeline(pass, greenPipeline);
            wgpuRenderPassEncoderDrawIndirect(pass, indirectBuf, kOffsetDrawFirstInst1);
            wgpuRenderPassEncoderSetIndexBuffer(
                pass, indexBuf, WGPUIndexFormat_Uint16, 0, indexBufSize);
            wgpuRenderPassEncoderDrawIndexedIndirect(
                pass, indirectBuf, kOffsetDrawIndexedFirstInst1);
        });

    recordOcclusionPass(
        1u,
        [&](WGPURenderPassEncoder pass)
        {
            wgpuRenderPassEncoderSetPipeline(pass, greenPipeline);
            wgpuRenderPassEncoderDrawIndirect(pass, indirectBuf, kOffsetDrawFirstInst0);
        });

    recordOcclusionPass(
        2u,
        [&](WGPURenderPassEncoder pass)
        {
            wgpuRenderPassEncoderExecuteBundles(pass, 1, &bundle);
        });

    recordOcclusionPass(
        3u,
        [&](WGPURenderPassEncoder pass)
        {
            wgpuRenderPassEncoderSetPipeline(pass, redPipeline);
            wgpuRenderPassEncoderDraw(pass, 3, 1, 0, 0);
            wgpuRenderPassEncoderSetPipeline(pass, greenPipeline);
            wgpuRenderPassEncoderDrawIndirect(pass, indirectBuf, kOffsetDrawFirstInst1);
        });

    wgpuCommandEncoderResolveQuerySet(enc, occlusionQs, 0, kQueryCount, queryResolveBuf, 0);
    wgpuCommandEncoderCopyBufferToBuffer(enc, queryResolveBuf, 0, queryReadBuf, 0, kQueryBufSize);

    WGPUCommandBuffer cmd = wgpuCommandEncoderFinish(enc, nullptr);
    if (cmd)
    {
        wgpuQueueSubmit(queue, 1, &cmd);
        wgpuCommandBufferRelease(cmd);
    }

    wgpuCommandEncoderRelease(enc);
}

static void RunIndirectFirstInstanceOcclusionCases(WGPUInstance instance,
                                                   WGPUDevice device,
                                                   WGPUQueue queue,
                                                   WGPUTexture rtTex,
                                                   WGPUTextureView rtView,
                                                   WGPURenderPipeline greenPipeline,
                                                   WGPURenderPipeline redPipeline,
                                                   WGPUBuffer indirectBuf,
                                                   WGPUBuffer indexBuf,
                                                   uint64_t indexBufSize,
                                                   WGPURenderBundle bundle)
{
    constexpr uint32_t kDim = 4;
    constexpr uint32_t kBytesPerRow = 256;
    constexpr uint64_t kReadbackSize = static_cast<uint64_t>(kDim) * kBytesPerRow;
    constexpr uint32_t kQueryCount = 4;
    constexpr uint64_t kQueryBufSize = static_cast<uint64_t>(kQueryCount) * sizeof(uint64_t);

    WGPUQuerySetDescriptor qsDesc{};
    qsDesc.label = sv("smoke_ifi_oqs");
    qsDesc.type = WGPUQueryType_Occlusion;
    qsDesc.count = kQueryCount;
    WGPUQuerySet occlusionQs = wgpuDeviceCreateQuerySet(device, &qsDesc);

    WGPUBufferDescriptor resolveDesc{};
    resolveDesc.label = sv("smoke_ifi_query_resolve");
    resolveDesc.size = kQueryBufSize;
    resolveDesc.usage = WGPUBufferUsage_QueryResolve | WGPUBufferUsage_CopySrc;
    WGPUBuffer queryResolveBuf = wgpuDeviceCreateBuffer(device, &resolveDesc);

    WGPUBufferDescriptor queryReadDesc{};
    queryReadDesc.label = sv("smoke_ifi_query_readback");
    queryReadDesc.size = kQueryBufSize;
    queryReadDesc.usage = WGPUBufferUsage_MapRead | WGPUBufferUsage_CopyDst;
    WGPUBuffer queryReadBuf = wgpuDeviceCreateBuffer(device, &queryReadDesc);

    WGPUBufferDescriptor pixelReadDesc{};
    pixelReadDesc.label = sv("smoke_ifi_oq_pixel_readback");
    pixelReadDesc.size = static_cast<uint64_t>(kQueryCount) * kReadbackSize;
    pixelReadDesc.usage = WGPUBufferUsage_MapRead | WGPUBufferUsage_CopyDst;
    WGPUBuffer pixelReadBuf = wgpuDeviceCreateBuffer(device, &pixelReadDesc);

    const bool queryBufsReady = queryResolveBuf != nullptr && queryReadBuf != nullptr;
    const bool ready = occlusionQs != nullptr && queryBufsReady && pixelReadBuf != nullptr;
    CHECK(ready, "indirect-first-instance occlusion query set and readback buffers created");

    if (ready)
    {
        EncodeIndirectFirstInstanceOcclusionBatch(device,
                                                  queue,
                                                  rtTex,
                                                  rtView,
                                                  greenPipeline,
                                                  redPipeline,
                                                  indirectBuf,
                                                  indexBuf,
                                                  indexBufSize,
                                                  bundle,
                                                  occlusionQs,
                                                  queryResolveBuf,
                                                  queryReadBuf,
                                                  pixelReadBuf,
                                                  kDim,
                                                  kBytesPerRow);

        constexpr size_t kSliceStride = static_cast<size_t>(kReadbackSize);
        std::vector<uint8_t> pixels(kQueryCount * kSliceStride, 0u);
        const bool pixelsMapped = ReadbackBuffer(instance, pixelReadBuf, pixels.data(), pixels.size());
        CHECK(pixelsMapped, "indirect-first-instance occlusion pixel readback mapped");

        if (pixelsMapped)
        {
            CheckRgba8PixelAt(
                pixels,
                0u * kSliceStride,
                kBytesPerRow,
                2u,
                2u,
                0u,
                0u,
                255u,
                255u,
                "IFI_OQ0",
                "occlusion query 0: drawIndirect/drawIndexedIndirect firstInstance=1 stays BLUE");
            CheckRgba8PixelAt(
                pixels,
                1u * kSliceStride,
                kBytesPerRow,
                2u,
                2u,
                0u,
                255u,
                0u,
                255u,
                "IFI_OQ1",
                "occlusion query 1: drawIndirect firstInstance=0 draws GREEN");
            CheckRgba8PixelAt(
                pixels,
                2u * kSliceStride,
                kBytesPerRow,
                2u,
                2u,
                0u,
                0u,
                255u,
                255u,
                "IFI_OQ2",
                "occlusion query 2: RenderBundle drawIndirect firstInstance=1 stays BLUE");
            CheckRgba8PixelAt(
                pixels,
                3u * kSliceStride,
                kBytesPerRow,
                2u,
                2u,
                255u,
                0u,
                0u,
                255u,
                "IFI_OQ3",
                "occlusion query 3: RED draw preserved across split indirect scope (stays RED)");
        }

        uint64_t queryResults[kQueryCount] = {UINT64_MAX, 0u, UINT64_MAX, 0u};
        const bool queriesMapped =
            ReadbackBuffer(instance, queryReadBuf, queryResults, sizeof(queryResults));
        CHECK(queriesMapped, "indirect-first-instance occlusion query readback mapped");

        if (queriesMapped)
        {
            const bool q0Ok = queryResults[0] == 0u;
            const bool q1Ok = queryResults[1] > 0u;
            const bool q2Ok = queryResults[2] == 0u;
            const bool q3Ok = queryResults[3] > 0u;
            const bool zeroQueriesOk = q0Ok && q2Ok;
            const bool drawQueriesOk = q1Ok && q3Ok;
            if (!zeroQueriesOk || !drawQueriesOk)
            {
                fprintf(stderr,
                        "  IFI_OQ RESULTS: q0=%llu (exp 0), q1=%llu (exp >0), q2=%llu (exp 0), q3=%llu (exp >0)\n",
                        static_cast<unsigned long long>(queryResults[0]),
                        static_cast<unsigned long long>(queryResults[1]),
                        static_cast<unsigned long long>(queryResults[2]),
                        static_cast<unsigned long long>(queryResults[3]));
            }

            CHECK(q0Ok,
                  "occlusion query 0 resolves to 0 when drawIndirect/drawIndexedIndirect firstInstance=1");
            CHECK(q1Ok,
                  "occlusion query 1 resolves > 0 when drawIndirect firstInstance=0 draws");
            CHECK(q2Ok,
                  "occlusion query 2 resolves to 0 when RenderBundle drawIndirect firstInstance=1");
            CHECK(q3Ok,
                  "occlusion query 3 resolves > 0 across RED draw + split filtered drawIndirect");
        }
    }

    if (pixelReadBuf)
        wgpuBufferRelease(pixelReadBuf);
    if (queryReadBuf)
        wgpuBufferRelease(queryReadBuf);
    if (queryResolveBuf)
        wgpuBufferRelease(queryResolveBuf);
    if (occlusionQs)
        wgpuQuerySetRelease(occlusionQs);
}

static void RunIndirectFirstInstanceDefaultDeviceTest(WGPUInstance instance,
                                                      WGPUAdapter adapter,
                                                      WGPUDevice device,
                                                      WGPUQueue queue)
{
    printf("\n--- 29. Indirect First Instance Default-Device Enforcement ---\n");

    const WGPUBool adapterHasIndirectFirstInstance =
        wgpuAdapterHasFeature(adapter, WGPUFeatureName_IndirectFirstInstance);
    printf("  adapter indirect-first-instance: %s\n",
           adapterHasIndirectFirstInstance == WGPU_TRUE ? "supported" : "unsupported");
    CHECK(wgpuDeviceHasFeature(device, WGPUFeatureName_IndirectFirstInstance) == WGPU_FALSE,
          "default smoke device does not enable indirect-first-instance");

    constexpr uint32_t kDim = 4;
    constexpr uint32_t kBytesPerRow = 256;
    constexpr uint64_t kReadbackSize = static_cast<uint64_t>(kDim) * kBytesPerRow;

    WGPUTextureDescriptor rtDesc{};
    rtDesc.label = sv("smoke_ifi_rt");
    rtDesc.usage = WGPUTextureUsage_RenderAttachment | WGPUTextureUsage_CopySrc;
    rtDesc.dimension = WGPUTextureDimension_2D;
    rtDesc.size = {kDim, kDim, 1};
    rtDesc.format = WGPUTextureFormat_RGBA8Unorm;
    rtDesc.mipLevelCount = 1;
    rtDesc.sampleCount = 1;
    WGPUTexture rtTex = wgpuDeviceCreateTexture(device, &rtDesc);
    WGPUTextureView rtView = rtTex ? wgpuTextureCreateView(rtTex, nullptr) : nullptr;
    CHECK(rtTex != nullptr && rtView != nullptr, "indirect-first-instance render target created");

    WGPUBufferDescriptor readDesc{};
    readDesc.label = sv("smoke_ifi_readback");
    readDesc.size = kReadbackSize;
    readDesc.usage = WGPUBufferUsage_MapRead | WGPUBufferUsage_CopyDst;
    WGPUBuffer readBuf = wgpuDeviceCreateBuffer(device, &readDesc);

    const char *wgsl = R"(
@vertex fn vs_main(@builtin(vertex_index) idx: u32) -> @builtin(position) vec4f {
    var pos = array<vec2f, 3>(
        vec2f(-1.0, -1.0),
        vec2f(3.0, -1.0),
        vec2f(-1.0, 3.0),
    );
    return vec4f(pos[idx], 0.0, 1.0);
}

@fragment fn fs_green() -> @location(0) vec4f {
    return vec4f(0.0, 1.0, 0.0, 1.0);
}

@fragment fn fs_red() -> @location(0) vec4f {
    return vec4f(1.0, 0.0, 0.0, 1.0);
}
)";

    WGPUShaderModule shader = CreateWgslShader(device, "smoke_ifi_shader", wgsl);

    WGPUPipelineLayoutDescriptor plDesc{};
    plDesc.label = sv("smoke_ifi_empty_pl");
    WGPUPipelineLayout emptyLayout = wgpuDeviceCreatePipelineLayout(device, &plDesc);

    WGPURenderPipeline pipeline =
        (shader && emptyLayout)
            ? CreateFullscreenRgba8Pipeline(device, emptyLayout, shader, "smoke_ifi_pipe", "fs_green")
            : nullptr;
    WGPURenderPipeline redPipeline =
        (shader && emptyLayout)
            ? CreateFullscreenRgba8Pipeline(device, emptyLayout, shader, "smoke_ifi_red_pipe", "fs_red")
            : nullptr;
    CHECK(pipeline != nullptr && redPipeline != nullptr,
          "indirect-first-instance green and red render pipelines created");

    constexpr uint64_t kOffsetDrawFirstInst1 = 0;
    constexpr uint64_t kOffsetDrawFirstInst0 = 16;
    constexpr uint64_t kOffsetDrawIndexedFirstInst1 = 32;
    constexpr uint64_t kOffsetDrawIndexedFirstInst0 = 64;

    const uint32_t indirectWords[24] = {
        3u,
        1u,
        0u,
        1u, // offset 0:  drawIndirect, firstInstance = 1
        3u,
        1u,
        0u,
        0u, // offset 16: drawIndirect, firstInstance = 0
        3u,
        1u,
        0u,
        0u,
        1u, // offset 32: drawIndexedIndirect, firstInstance = 1
        0u,
        0u,
        0u, // pad to 64
        3u,
        1u,
        0u,
        0u,
        0u, // offset 64: drawIndexedIndirect, firstInstance = 0
        0u,
        0u,
        0u,
    };

    WGPUBufferDescriptor indDesc{};
    indDesc.label = sv("smoke_ifi_indirect_buf");
    indDesc.size = sizeof(indirectWords);
    indDesc.usage = WGPUBufferUsage_Indirect | WGPUBufferUsage_CopyDst;
    WGPUBuffer indirectBuf = wgpuDeviceCreateBuffer(device, &indDesc);
    if (indirectBuf)
        wgpuQueueWriteBuffer(queue, indirectBuf, 0, indirectWords, sizeof(indirectWords));

    const uint16_t indices[4] = {0u, 1u, 2u, 0u};
    WGPUBufferDescriptor idxDesc{};
    idxDesc.label = sv("smoke_ifi_index_buf");
    idxDesc.size = sizeof(indices);
    idxDesc.usage = WGPUBufferUsage_Index | WGPUBufferUsage_CopyDst;
    WGPUBuffer indexBuf = wgpuDeviceCreateBuffer(device, &idxDesc);
    if (indexBuf)
        wgpuQueueWriteBuffer(queue, indexBuf, 0, indices, sizeof(indices));

    const WGPUTextureFormat bundleColorFormat = WGPUTextureFormat_RGBA8Unorm;
    WGPURenderBundleEncoderDescriptor rbeDesc{};
    rbeDesc.label = sv("smoke_ifi_bundle_enc");
    rbeDesc.colorFormatCount = 1;
    rbeDesc.colorFormats = &bundleColorFormat;
    rbeDesc.depthStencilFormat = WGPUTextureFormat_Undefined;
    rbeDesc.sampleCount = 1;
    rbeDesc.depthReadOnly = WGPU_FALSE;
    rbeDesc.stencilReadOnly = WGPU_FALSE;

    WGPURenderBundleEncoder rbe =
        (pipeline && indirectBuf) ? wgpuDeviceCreateRenderBundleEncoder(device, &rbeDesc) : nullptr;
    if (rbe)
    {
        wgpuRenderBundleEncoderSetPipeline(rbe, pipeline);
        wgpuRenderBundleEncoderDrawIndirect(rbe, indirectBuf, kOffsetDrawFirstInst1);
    }

    WGPURenderBundle bundle = rbe ? wgpuRenderBundleEncoderFinish(rbe, nullptr) : nullptr;
    CHECK(bundle != nullptr, "render bundle with drawIndirect(firstInstance=1) created");

    if (rtView && readBuf && pipeline && indirectBuf && indexBuf && bundle)
    {
        auto runCase = [&](const char *checkMsg,
                           auto &&recordFn,
                           uint8_t expR,
                           uint8_t expG,
                           uint8_t expB)
        {
            WGPUCommandEncoder enc = wgpuDeviceCreateCommandEncoder(device, nullptr);

            WGPURenderPassColorAttachment colorAtt{};
            colorAtt.view = rtView;
            colorAtt.depthSlice = WGPU_DEPTH_SLICE_UNDEFINED;
            colorAtt.loadOp = WGPULoadOp_Clear;
            colorAtt.storeOp = WGPUStoreOp_Store;
            colorAtt.clearValue = {0.0, 0.0, 1.0, 1.0};

            WGPURenderPassDescriptor rpDesc{};
            rpDesc.label = sv("smoke_ifi_pass");
            rpDesc.colorAttachmentCount = 1;
            rpDesc.colorAttachments = &colorAtt;

            WGPURenderPassEncoder pass =
                enc ? wgpuCommandEncoderBeginRenderPass(enc, &rpDesc) : nullptr;
            if (pass)
            {
                recordFn(pass);
                wgpuRenderPassEncoderEnd(pass);
                wgpuRenderPassEncoderRelease(pass);
            }

            if (enc)
            {
                WGPUTexelCopyTextureInfo copySrc{};
                copySrc.texture = rtTex;
                copySrc.mipLevel = 0;
                copySrc.origin = {0, 0, 0};
                copySrc.aspect = WGPUTextureAspect_All;

                WGPUTexelCopyBufferInfo copyDst{};
                copyDst.buffer = readBuf;
                copyDst.layout.offset = 0;
                copyDst.layout.bytesPerRow = kBytesPerRow;
                copyDst.layout.rowsPerImage = kDim;

                const WGPUExtent3D extent{kDim, kDim, 1};
                wgpuCommandEncoderCopyTextureToBuffer(enc, &copySrc, &copyDst, &extent);

                WGPUCommandBuffer cmd = wgpuCommandEncoderFinish(enc, nullptr);
                if (cmd)
                {
                    wgpuQueueSubmit(queue, 1, &cmd);
                    wgpuCommandBufferRelease(cmd);
                }

                wgpuCommandEncoderRelease(enc);
            }

            std::vector<uint8_t> pixels(static_cast<size_t>(kReadbackSize), 0u);
            const bool mapped = ReadbackBuffer(instance, readBuf, pixels.data(), pixels.size());
            const uint8_t *px = pixels.data() + static_cast<size_t>(2) * kBytesPerRow + 2 * 4;
            const bool match = mapped &&
                               px[0] == expR &&
                               px[1] == expG &&
                               px[2] == expB &&
                               px[3] == 255u;
            if (!match)
            {
                fprintf(stderr,
                        "  IFI MISMATCH (%s): mapped=%d got (%u, %u, %u, %u), expected (%u, %u, %u, 255)\n",
                        checkMsg, mapped ? 1 : 0, px[0], px[1], px[2], px[3], expR, expG, expB);
            }

            CHECK(match, checkMsg);
        };

        runCase(
            "drawIndirect with firstInstance=1 is a no-op on default device (stays BLUE)",
            [&](WGPURenderPassEncoder pass)
            {
                wgpuRenderPassEncoderSetPipeline(pass, pipeline);
                wgpuRenderPassEncoderDrawIndirect(pass, indirectBuf, kOffsetDrawFirstInst1);
            },
            0u, 0u, 255u);

        runCase(
            "drawIndirect with firstInstance=0 draws fullscreen GREEN",
            [&](WGPURenderPassEncoder pass)
            {
                wgpuRenderPassEncoderSetPipeline(pass, pipeline);
                wgpuRenderPassEncoderDrawIndirect(pass, indirectBuf, kOffsetDrawFirstInst0);
            },
            0u, 255u, 0u);

        runCase(
            "drawIndexedIndirect with firstInstance=1 is a no-op on default device (stays BLUE)",
            [&](WGPURenderPassEncoder pass)
            {
                wgpuRenderPassEncoderSetPipeline(pass, pipeline);
                wgpuRenderPassEncoderSetIndexBuffer(pass, indexBuf, WGPUIndexFormat_Uint16, 0, sizeof(indices));
                wgpuRenderPassEncoderDrawIndexedIndirect(pass, indirectBuf, kOffsetDrawIndexedFirstInst1);
            },
            0u, 0u, 255u);

        runCase(
            "RenderBundle drawIndirect with firstInstance=1 is a no-op on default device (stays BLUE)",
            [&](WGPURenderPassEncoder pass)
            {
                wgpuRenderPassEncoderExecuteBundles(pass, 1, &bundle);
            },
            0u, 0u, 255u);

        runCase(
            "drawIndexedIndirect with firstInstance=0 draws fullscreen GREEN",
            [&](WGPURenderPassEncoder pass)
            {
                wgpuRenderPassEncoderSetPipeline(pass, pipeline);
                wgpuRenderPassEncoderSetIndexBuffer(pass, indexBuf, WGPUIndexFormat_Uint16, 0, sizeof(indices));
                wgpuRenderPassEncoderDrawIndexedIndirect(pass, indirectBuf, kOffsetDrawIndexedFirstInst0);
            },
            0u, 255u, 0u);

        if (redPipeline)
        {
            RunIndirectFirstInstanceOcclusionCases(instance,
                                                   device,
                                                   queue,
                                                   rtTex,
                                                   rtView,
                                                   pipeline,
                                                   redPipeline,
                                                   indirectBuf,
                                                   indexBuf,
                                                   sizeof(indices),
                                                   bundle);
        }

        WGPURenderBundleEncoder indexedEncoder = wgpuDeviceCreateRenderBundleEncoder(device, &rbeDesc);
        wgpuRenderBundleEncoderSetPipeline(indexedEncoder, pipeline);
        wgpuRenderBundleEncoderSetIndexBuffer(indexedEncoder, indexBuf, WGPUIndexFormat_Uint16, 0, sizeof(indices));
        wgpuRenderBundleEncoderDrawIndexedIndirect(indexedEncoder, indirectBuf, kOffsetDrawIndexedFirstInst0);
        WGPURenderBundle indexedBundle = wgpuRenderBundleEncoderFinish(indexedEncoder, nullptr);
        wgpuRenderBundleEncoderRelease(indexedEncoder);

        wgpuBufferDestroy(indirectBuf);
        for (WGPURenderBundle replay : {bundle, indexedBundle})
        {
            const char *label = replay == bundle ? "destroyed drawIndirect buffer" : "destroyed drawIndexedIndirect buffer";
            printf("  %s\n", label);

            wgpuDevicePushErrorScope(device, WGPUErrorFilter_Validation);
            wgpuDevicePushErrorScope(device, WGPUErrorFilter_OutOfMemory);

            WGPURenderPassColorAttachment color{};
            color.view = rtView;
            color.depthSlice = WGPU_DEPTH_SLICE_UNDEFINED;
            color.loadOp = WGPULoadOp_Clear;
            color.storeOp = WGPUStoreOp_Store;

            WGPURenderPassDescriptor desc{};
            desc.colorAttachmentCount = 1;
            desc.colorAttachments = &color;

            WGPUCommandEncoder encoder = wgpuDeviceCreateCommandEncoder(device, nullptr);
            WGPURenderPassEncoder pass = wgpuCommandEncoderBeginRenderPass(encoder, &desc);
            wgpuRenderPassEncoderExecuteBundles(pass, 1, &replay);
            wgpuRenderPassEncoderEnd(pass);
            wgpuRenderPassEncoderRelease(pass);
            WGPUCommandBuffer cmd = wgpuCommandEncoderFinish(encoder, nullptr);
            wgpuCommandEncoderRelease(encoder);

            CHECK(PopValidationError(device) == WGPUErrorType_NoError, "bundle replay reports no OOM");
            CHECK(PopValidationError(device) == WGPUErrorType_NoError, "bundle replay defers validation to submit");

            wgpuDevicePushErrorScope(device, WGPUErrorFilter_Validation);
            wgpuQueueSubmit(queue, 1, &cmd);
            CHECK(PopValidationError(device) == WGPUErrorType_Validation, "submit rejects destroyed indirect buffer");
            wgpuCommandBufferRelease(cmd);
        }

        wgpuRenderBundleRelease(indexedBundle);
    }

    if (bundle)
        wgpuRenderBundleRelease(bundle);
    if (rbe)
        wgpuRenderBundleEncoderRelease(rbe);
    if (indexBuf)
        wgpuBufferRelease(indexBuf);
    if (indirectBuf)
        wgpuBufferRelease(indirectBuf);
    if (redPipeline)
        wgpuRenderPipelineRelease(redPipeline);
    if (pipeline)
        wgpuRenderPipelineRelease(pipeline);
    if (emptyLayout)
        wgpuPipelineLayoutRelease(emptyLayout);
    if (shader)
        wgpuShaderModuleRelease(shader);
    if (readBuf)
        wgpuBufferRelease(readBuf);
    if (rtView)
        wgpuTextureViewRelease(rtView);
    if (rtTex)
        wgpuTextureRelease(rtTex);
}

static void RunWgslDirectiveWhitespaceTest(WGPUDevice device)
{
    printf("\n--- 29B. WGSL 4.2 Blankspace & Standalone CR Directive Feature Detection ---\n");

    CHECK(wgpuDeviceHasFeature(device, WGPUFeatureName_Subgroups) == WGPU_FALSE,
          "default smoke device does not enable subgroups");

    struct WgslDirectiveCase
    {
        const char *label;
        const char *wgsl;
        WGPUErrorType expectedError;
        const char *checkMsg;
    };

    static constexpr WgslDirectiveCase kCases[] = {
        {
            "wgsl_enable_formfeed",
            "enable\x0Csubgroups;\n@compute @workgroup_size(1) fn main() {}",
            WGPUErrorType_Validation,
            "WGSL form-feed blankspace enable subgroups triggers validation error",
        },
        {
            "wgsl_enable_after_cr_comment",
            "// comment\renable subgroups;\n@compute @workgroup_size(1) fn main() {}",
            WGPUErrorType_Validation,
            "WGSL standalone CR terminates line comment before enable subgroups",
        },
        {
            "wgsl_enable_utf8_nel",
            "enable\xC2\x85subgroups;\n@compute @workgroup_size(1) fn main() {}",
            WGPUErrorType_Validation,
            "WGSL UTF-8 U+0085 NEL blankspace enable subgroups triggers validation error",
        },
        {
            "wgsl_line_commented_enable",
            "// enable subgroups;\n@compute @workgroup_size(1) fn main() {}",
            WGPUErrorType_NoError,
            "WGSL line-commented enable subgroups succeeds without error",
        },
        {
            "wgsl_block_commented_enable",
            "/* enable subgroups; */\n@compute @workgroup_size(1) fn main() {}",
            WGPUErrorType_NoError,
            "WGSL block-commented enable subgroups succeeds without error",
        },
    };

    for (const WgslDirectiveCase &tc : kCases)
    {
        wgpuDevicePushErrorScope(device, WGPUErrorFilter_Validation);

        WGPUShaderModule sm = CreateWgslShader(device, tc.label, tc.wgsl);
        const WGPUErrorType err = PopValidationError(device);
        const bool moduleOk = tc.expectedError != WGPUErrorType_NoError || sm != nullptr;
        const bool ok = err == tc.expectedError && moduleOk;
        if (!ok)
        {
            fprintf(stderr,
                    "  WGSL_DIRECTIVE MISMATCH (%s): got error=%d, expected=%d, module=%s\n",
                    tc.label,
                    static_cast<int>(err),
                    static_cast<int>(tc.expectedError),
                    sm ? "non-null" : "null");
        }

        CHECK(ok, tc.checkMsg);

        if (sm)
            wgpuShaderModuleRelease(sm);
    }
}

struct MidPassBundleVbRig
{
    WGPUBuffer vb = nullptr;
    WGPUShaderModule computeShader = nullptr;
    WGPUComputePipeline computePipeline = nullptr;
    WGPUBindGroupLayout computeBgl = nullptr;
    WGPUBindGroup computeBg = nullptr;
    WGPUShaderModule renderShader = nullptr;
    WGPURenderPipeline renderPipeline = nullptr;
    WGPURenderBundle bundle = nullptr;
};

static void ReleaseMidPassBundleVbRig(MidPassBundleVbRig &rig)
{
    if (rig.bundle)
        wgpuRenderBundleRelease(rig.bundle);
    if (rig.renderPipeline)
        wgpuRenderPipelineRelease(rig.renderPipeline);
    if (rig.renderShader)
        wgpuShaderModuleRelease(rig.renderShader);
    if (rig.computeBg)
        wgpuBindGroupRelease(rig.computeBg);
    if (rig.computeBgl)
        wgpuBindGroupLayoutRelease(rig.computeBgl);
    if (rig.computePipeline)
        wgpuComputePipelineRelease(rig.computePipeline);
    if (rig.computeShader)
        wgpuShaderModuleRelease(rig.computeShader);
    if (rig.vb)
        wgpuBufferRelease(rig.vb);
}

static WGPURenderPipeline CreateMidPassBundleVbRenderPipeline(WGPUDevice device,
                                                              WGPUShaderModule shader)
{
    if (!shader)
        return nullptr;

    WGPUVertexAttribute attr{};
    attr.format = WGPUVertexFormat_Float32x2;
    attr.offset = 0;
    attr.shaderLocation = 0;

    WGPUVertexBufferLayout vbLayout{};
    vbLayout.stepMode = WGPUVertexStepMode_Vertex;
    vbLayout.arrayStride = 2u * sizeof(float);
    vbLayout.attributeCount = 1;
    vbLayout.attributes = &attr;

    WGPUColorTargetState colorTarget{};
    colorTarget.format = WGPUTextureFormat_RGBA8Unorm;
    colorTarget.writeMask = WGPUColorWriteMask_All;

    WGPUFragmentState fragment{};
    fragment.module = shader;
    fragment.entryPoint = sv("fs_main");
    fragment.targetCount = 1;
    fragment.targets = &colorTarget;

    WGPURenderPipelineDescriptor rpDesc{};
    rpDesc.label = sv("smoke_midpass_bundle_vb_pipe");
    rpDesc.layout = nullptr;
    rpDesc.vertex.module = shader;
    rpDesc.vertex.entryPoint = sv("vs_main");
    rpDesc.vertex.bufferCount = 1;
    rpDesc.vertex.buffers = &vbLayout;
    rpDesc.primitive.topology = WGPUPrimitiveTopology_TriangleList;
    rpDesc.primitive.frontFace = WGPUFrontFace_CCW;
    rpDesc.primitive.cullMode = WGPUCullMode_None;
    rpDesc.multisample.count = 1;
    rpDesc.multisample.mask = 0xFFFFFFFFu;
    rpDesc.multisample.alphaToCoverageEnabled = WGPU_FALSE;
    rpDesc.fragment = &fragment;

    return wgpuDeviceCreateRenderPipeline(device, &rpDesc);
}

static WGPURenderBundle RecordBindGroupLessVbBundle(WGPUDevice device,
                                                    WGPURenderPipeline pipeline,
                                                    WGPUBuffer vb,
                                                    uint64_t vbSize)
{
    if (!pipeline || !vb)
        return nullptr;

    const WGPUTextureFormat colorFormat = WGPUTextureFormat_RGBA8Unorm;
    WGPURenderBundleEncoderDescriptor rbeDesc{};
    rbeDesc.label = sv("smoke_midpass_bundle_vb_rbe");
    rbeDesc.colorFormatCount = 1;
    rbeDesc.colorFormats = &colorFormat;
    rbeDesc.depthStencilFormat = WGPUTextureFormat_Undefined;
    rbeDesc.sampleCount = 1;
    rbeDesc.depthReadOnly = WGPU_FALSE;
    rbeDesc.stencilReadOnly = WGPU_FALSE;

    WGPURenderBundleEncoder rbe = wgpuDeviceCreateRenderBundleEncoder(device, &rbeDesc);
    if (!rbe)
        return nullptr;

    wgpuRenderBundleEncoderSetPipeline(rbe, pipeline);
    wgpuRenderBundleEncoderSetVertexBuffer(rbe, 0, vb, 0, vbSize);
    wgpuRenderBundleEncoderDraw(rbe, 3, 1, 0, 0);

    WGPURenderBundle bundle = wgpuRenderBundleEncoderFinish(rbe, nullptr);
    wgpuRenderBundleEncoderRelease(rbe);
    return bundle;
}

static MidPassBundleVbRig CreateMidPassBundleVbRig(WGPUDevice device)
{
    constexpr uint64_t kVertexBufSize = 3u * 2u * sizeof(float);

    MidPassBundleVbRig rig{};

    WGPUBufferDescriptor vbDesc{};
    vbDesc.label = sv("smoke_midpass_bundle_vb");
    vbDesc.size = kVertexBufSize;
    vbDesc.usage = WGPUBufferUsage_Storage | WGPUBufferUsage_Vertex;
    rig.vb = wgpuDeviceCreateBuffer(device, &vbDesc);

    const char *computeWgsl = R"(
@group(0) @binding(0) var<storage, read_write> verts: array<vec2f>;

@compute @workgroup_size(1) fn cs_main() {
    verts[0] = vec2f(-1.0, -1.0);
    verts[1] = vec2f(3.0, -1.0);
    verts[2] = vec2f(-1.0, 3.0);
}
)";

    rig.computeShader = CreateWgslShader(device, "smoke_midpass_bundle_cs", computeWgsl);

    WGPUComputePipelineDescriptor cpDesc{};
    cpDesc.label = sv("smoke_midpass_bundle_cs_pipe");
    cpDesc.layout = nullptr;
    cpDesc.compute.module = rig.computeShader;
    cpDesc.compute.entryPoint = sv("cs_main");
    rig.computePipeline =
        rig.computeShader ? wgpuDeviceCreateComputePipeline(device, &cpDesc) : nullptr;

    rig.computeBgl =
        rig.computePipeline
            ? wgpuComputePipelineGetBindGroupLayout(rig.computePipeline, 0)
            : nullptr;

    WGPUBindGroupEntry bgEntry{};
    bgEntry.binding = 0;
    bgEntry.buffer = rig.vb;
    bgEntry.offset = 0;
    bgEntry.size = kVertexBufSize;

    WGPUBindGroupDescriptor bgDesc{};
    bgDesc.label = sv("smoke_midpass_bundle_cs_bg");
    bgDesc.layout = rig.computeBgl;
    bgDesc.entryCount = 1;
    bgDesc.entries = &bgEntry;
    const bool bgInputsReady = rig.computeBgl != nullptr && rig.vb != nullptr;
    rig.computeBg = bgInputsReady ? wgpuDeviceCreateBindGroup(device, &bgDesc) : nullptr;

    const char *renderWgsl = R"(
@vertex fn vs_main(@location(0) pos: vec2f) -> @builtin(position) vec4f {
    return vec4f(pos, 0.0, 1.0);
}

@fragment fn fs_main() -> @location(0) vec4f {
    return vec4f(0.0, 1.0, 0.0, 1.0);
}
)";

    rig.renderShader = CreateWgslShader(device, "smoke_midpass_bundle_rs", renderWgsl);
    rig.renderPipeline = CreateMidPassBundleVbRenderPipeline(device, rig.renderShader);
    rig.bundle = RecordBindGroupLessVbBundle(device, rig.renderPipeline, rig.vb, kVertexBufSize);

    return rig;
}

static void EncodeMidPassBundleInputBufferBarrierPasses(WGPUDevice device,
                                                        WGPUQueue queue,
                                                        const MidPassBundleVbRig &rig,
                                                        WGPUTexture rtTex,
                                                        WGPUTextureView rtView,
                                                        WGPUQuerySet occlusionQs,
                                                        WGPUBuffer queryResolveBuf,
                                                        WGPUBuffer queryReadBuf,
                                                        WGPUBuffer pixelReadBuf,
                                                        uint32_t dim,
                                                        uint32_t bytesPerRow,
                                                        bool useBundle)
{
    WGPUCommandEncoder enc = wgpuDeviceCreateCommandEncoder(device, nullptr);
    if (!enc)
        return;

    WGPUComputePassDescriptor cpDesc{};
    cpDesc.label = sv(useBundle ? "smoke_midpass_bundle_cpass" : "smoke_direct_vb_cpass");
    WGPUComputePassEncoder cpass = wgpuCommandEncoderBeginComputePass(enc, &cpDesc);
    if (cpass)
    {
        wgpuComputePassEncoderSetPipeline(cpass, rig.computePipeline);
        wgpuComputePassEncoderSetBindGroup(cpass, 0, rig.computeBg, 0, nullptr);
        wgpuComputePassEncoderDispatchWorkgroups(cpass, 1, 1, 1);
        wgpuComputePassEncoderEnd(cpass);
        wgpuComputePassEncoderRelease(cpass);
    }

    WGPURenderPassColorAttachment rtAtt{};
    rtAtt.view = rtView;
    rtAtt.depthSlice = WGPU_DEPTH_SLICE_UNDEFINED;
    rtAtt.loadOp = WGPULoadOp_Clear;
    rtAtt.storeOp = WGPUStoreOp_Store;
    rtAtt.clearValue = {0.0, 0.0, 1.0, 1.0};

    WGPURenderPassDescriptor rpDesc{};
    rpDesc.label = sv(useBundle ? "smoke_midpass_bundle_rpass" : "smoke_direct_vb_rpass");
    rpDesc.colorAttachmentCount = 1;
    rpDesc.colorAttachments = &rtAtt;
    rpDesc.occlusionQuerySet = occlusionQs;

    WGPURenderPassEncoder rpass = wgpuCommandEncoderBeginRenderPass(enc, &rpDesc);
    if (rpass)
    {
        if (useBundle)
        {
            wgpuRenderPassEncoderBeginOcclusionQuery(rpass, 0);
            wgpuRenderPassEncoderExecuteBundles(rpass, 1, &rig.bundle);
            wgpuRenderPassEncoderEndOcclusionQuery(rpass);
        }
        else
        {
            wgpuRenderPassEncoderSetPipeline(rpass, rig.renderPipeline);
            wgpuRenderPassEncoderBeginOcclusionQuery(rpass, 0);
            wgpuRenderPassEncoderSetVertexBuffer(rpass, 0, rig.vb, 0, 24u);
            wgpuRenderPassEncoderDraw(rpass, 3, 1, 0, 0);
            wgpuRenderPassEncoderEndOcclusionQuery(rpass);
        }

        wgpuRenderPassEncoderEnd(rpass);
        wgpuRenderPassEncoderRelease(rpass);
    }

    wgpuCommandEncoderResolveQuerySet(enc, occlusionQs, 0, 1, queryResolveBuf, 0);
    wgpuCommandEncoderCopyBufferToBuffer(
        enc, queryResolveBuf, 0, queryReadBuf, 0, sizeof(uint64_t));

    WGPUTexelCopyTextureInfo copySrc{};
    copySrc.texture = rtTex;
    copySrc.mipLevel = 0;
    copySrc.origin = {0, 0, 0};
    copySrc.aspect = WGPUTextureAspect_All;

    WGPUTexelCopyBufferInfo copyDst{};
    copyDst.buffer = pixelReadBuf;
    copyDst.layout.offset = 0;
    copyDst.layout.bytesPerRow = bytesPerRow;
    copyDst.layout.rowsPerImage = dim;

    const WGPUExtent3D extent{dim, dim, 1};
    wgpuCommandEncoderCopyTextureToBuffer(enc, &copySrc, &copyDst, &extent);

    WGPUCommandBuffer cmd = wgpuCommandEncoderFinish(enc, nullptr);
    if (cmd)
    {
        wgpuQueueSubmit(queue, 1, &cmd);
        wgpuCommandBufferRelease(cmd);
    }

    wgpuCommandEncoderRelease(enc);
}

static void VerifyMidPassBundleInputBufferBarrierReadback(WGPUInstance instance,
                                                          WGPUBuffer pixelReadBuf,
                                                          WGPUBuffer queryReadBuf,
                                                          uint32_t dim,
                                                          uint32_t bytesPerRow,
                                                          bool useBundle)
{
    const size_t readbackSize = static_cast<size_t>(dim) * bytesPerRow;
    std::vector<uint8_t> pixels(readbackSize, 0xFFu);
    const bool pixelsMapped = ReadbackBuffer(instance, pixelReadBuf, pixels.data(), pixels.size());
    CHECK(pixelsMapped,
          useBundle ? "mid-pass bundle vertex-buffer barrier pixel readback mapped"
                    : "direct mid-query vertex-buffer barrier pixel readback mapped");

    if (pixelsMapped)
    {
        CheckRgba8PixelAt(
            pixels,
            0u,
            bytesPerRow,
            2u,
            2u,
            0u,
            255u,
            0u,
            255u,
            useBundle ? "MID_PASS_BUNDLE_VB" : "DIRECT_QUERY_VB",
            useBundle
                ? "mid-pass bind-group-less RenderBundle reads compute-written vertex buffer as GREEN (0,255,0,255)"
                : "direct SetVertexBuffer inside active occlusion query reads compute-written vertex buffer as GREEN (0,255,0,255)");
    }

    uint64_t queryResult = 0u;
    const bool queryMapped =
        ReadbackBuffer(instance, queryReadBuf, &queryResult, sizeof(queryResult));
    CHECK(queryMapped,
          useBundle ? "mid-pass bundle vertex-buffer barrier occlusion query readback mapped"
                    : "direct mid-query vertex-buffer barrier occlusion query readback mapped");

    if (queryMapped)
    {
        const bool queryPassed = queryResult > 0u;
        if (!queryPassed)
        {
            fprintf(stderr,
                    "  %s QUERY MISMATCH: got %llu, expected > 0\n",
                    useBundle ? "MID_PASS_BUNDLE_VB" : "DIRECT_QUERY_VB",
                    static_cast<unsigned long long>(queryResult));
        }

        CHECK(queryPassed,
              useBundle
                  ? "occlusion query survives mid-pass bind-group-less RenderBundle barrier split (> 0)"
                  : "occlusion query survives direct mid-query SetVertexBuffer barrier split (> 0)");
    }
}

static void RunMidPassInputBufferBarrierCase(WGPUInstance instance,
                                             WGPUDevice device,
                                             WGPUQueue queue,
                                             bool useBundle)
{
    constexpr uint32_t kDim = 4;
    constexpr uint32_t kBytesPerRow = 256;
    constexpr uint64_t kReadbackSize = static_cast<uint64_t>(kDim) * kBytesPerRow;

    MidPassBundleVbRig rig = CreateMidPassBundleVbRig(device);
    const bool computeReady =
        rig.vb != nullptr &&
        rig.computePipeline != nullptr &&
        rig.computeBg != nullptr;
    const bool bundleReady = rig.renderPipeline != nullptr && rig.bundle != nullptr;
    const bool rigReady = computeReady && bundleReady;
    CHECK(rigReady,
          useBundle
              ? "mid-pass bundle vertex buffer, compute pipeline/bind group, render pipeline, and bind-group-less bundle created"
              : "direct mid-query vertex buffer, compute pipeline/bind group, and render pipeline created");

    WGPUTextureDescriptor rtDesc{};
    rtDesc.label = sv(useBundle ? "smoke_midpass_bundle_rt" : "smoke_direct_vb_rt");
    rtDesc.usage = WGPUTextureUsage_RenderAttachment | WGPUTextureUsage_CopySrc;
    rtDesc.dimension = WGPUTextureDimension_2D;
    rtDesc.size = {kDim, kDim, 1};
    rtDesc.format = WGPUTextureFormat_RGBA8Unorm;
    rtDesc.mipLevelCount = 1;
    rtDesc.sampleCount = 1;
    WGPUTexture rtTex = wgpuDeviceCreateTexture(device, &rtDesc);
    WGPUTextureView rtView = rtTex ? wgpuTextureCreateView(rtTex, nullptr) : nullptr;

    WGPUQuerySetDescriptor qsDesc{};
    qsDesc.label = sv(useBundle ? "smoke_midpass_bundle_oqs" : "smoke_direct_vb_oqs");
    qsDesc.type = WGPUQueryType_Occlusion;
    qsDesc.count = 1;
    WGPUQuerySet occlusionQs = wgpuDeviceCreateQuerySet(device, &qsDesc);

    WGPUBufferDescriptor resolveDesc{};
    resolveDesc.label = sv("smoke_midpass_query_resolve");
    resolveDesc.size = sizeof(uint64_t);
    resolveDesc.usage = WGPUBufferUsage_QueryResolve | WGPUBufferUsage_CopySrc;
    WGPUBuffer queryResolveBuf = wgpuDeviceCreateBuffer(device, &resolveDesc);

    WGPUBufferDescriptor queryReadDesc{};
    queryReadDesc.label = sv("smoke_midpass_query_readback");
    queryReadDesc.size = sizeof(uint64_t);
    queryReadDesc.usage = WGPUBufferUsage_MapRead | WGPUBufferUsage_CopyDst;
    WGPUBuffer queryReadBuf = wgpuDeviceCreateBuffer(device, &queryReadDesc);

    WGPUBufferDescriptor pixelReadDesc{};
    pixelReadDesc.label = sv("smoke_midpass_pixel_readback");
    pixelReadDesc.size = kReadbackSize;
    pixelReadDesc.usage = WGPUBufferUsage_MapRead | WGPUBufferUsage_CopyDst;
    WGPUBuffer pixelReadBuf = wgpuDeviceCreateBuffer(device, &pixelReadDesc);

    const bool targetsReady = rtTex != nullptr && rtView != nullptr;
    const bool queryReady =
        occlusionQs != nullptr &&
        queryResolveBuf != nullptr &&
        queryReadBuf != nullptr;
    const bool outputsReady = targetsReady && queryReady && pixelReadBuf != nullptr;
    CHECK(outputsReady,
          useBundle
              ? "mid-pass bundle render target, occlusion query set, and readback buffers created"
              : "direct mid-query render target, occlusion query set, and readback buffers created");

    if (rigReady && outputsReady)
    {
        EncodeMidPassBundleInputBufferBarrierPasses(device,
                                                    queue,
                                                    rig,
                                                    rtTex,
                                                    rtView,
                                                    occlusionQs,
                                                    queryResolveBuf,
                                                    queryReadBuf,
                                                    pixelReadBuf,
                                                    kDim,
                                                    kBytesPerRow,
                                                    useBundle);

        VerifyMidPassBundleInputBufferBarrierReadback(
            instance, pixelReadBuf, queryReadBuf, kDim, kBytesPerRow, useBundle);
    }

    ReleaseMidPassBundleVbRig(rig);
    if (pixelReadBuf)
        wgpuBufferRelease(pixelReadBuf);
    if (queryReadBuf)
        wgpuBufferRelease(queryReadBuf);
    if (queryResolveBuf)
        wgpuBufferRelease(queryResolveBuf);
    if (occlusionQs)
        wgpuQuerySetRelease(occlusionQs);
    if (rtView)
        wgpuTextureViewRelease(rtView);
    if (rtTex)
        wgpuTextureRelease(rtTex);
}

static void RunMidPassBundleInputBufferBarrierTest(WGPUInstance instance,
                                                   WGPUDevice device,
                                                   WGPUQueue queue)
{
    printf("\n--- 29C. Mid-Pass RenderBundle & Direct Input-Buffer Barriers (Active Query) ---\n");
    RunMidPassInputBufferBarrierCase(instance, device, queue, true);
    RunMidPassInputBufferBarrierCase(instance, device, queue, false);
}

int main(int argc, char *argv[])
{
    pe::Log::Init();
    setvbuf(stdout, nullptr, _IONBF, 0);
    printf("=== PhasmaWebGPU Smoke Test ===\n\n");

    const pwgpu::test::RunOptions runOptions = pwgpu::test::ParseRunOptions(argc, argv);
    if (!runOptions.Succeeded())
    {
        fprintf(stderr, "%s\n", runOptions.error.c_str());
        return 1;
    }

    const pe::GraphicsApiSelection apiSelection = pe::ResolveGraphicsApi(argc, argv, nullptr, false);
    if (!apiSelection.Succeeded())
    {
        fprintf(stderr, "%s\n", apiSelection.error.c_str());
        return 1;
    }
    PeGraphicsApi api = apiSelection.api;

    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS) < 0)
    {
        fprintf(stderr, "SDL_Init failed: %s\n", SDL_GetError());
        return 1;
    }

    std::string displayError;
    if (!pwgpu::test::ValidateDisplayIndex(runOptions.displayIndex, displayError))
    {
        fprintf(stderr, "%s\n", displayError.c_str());
        SDL_Quit();
        return 1;
    }

    uint32_t windowFlags = SDL_WINDOW_HIDDEN | SDL_WINDOW_VULKAN;
    if (api == PE_GRAPHICS_API_DX12)
        windowFlags &= ~SDL_WINDOW_VULKAN;
    SDL_Window *window = SDL_CreateWindow("WebGPU Smoke Test",
                                          SDL_WINDOWPOS_CENTERED_DISPLAY(runOptions.displayIndex),
                                          SDL_WINDOWPOS_CENTERED_DISPLAY(runOptions.displayIndex),
                                          64,
                                          64,
                                          windowFlags);
    if (!window)
    {
        fprintf(stderr, "SDL_CreateWindow failed: %s\n", SDL_GetError());
        SDL_Quit();
        return 1;
    }

    pe::EventSystem::Init();
    pe::RHII.Init(window, api);
    printf("[RHI] %s initialized on %s\n\n", PeGraphicsApiName(pe::RHII.GetApi()), pe::RHII.GetGpuName().c_str());

    // 1. Instance

    printf("--- 1. Instance ---\n");

    WGPUInstance instance = wgpuCreateInstance(nullptr);
    CHECK(instance != nullptr, "wgpuCreateInstance returns non-null");

    // 2. Adapter

    printf("\n--- 2. Adapter ---\n");

    WGPUAdapter adapter = nullptr;
    WGPURequestAdapterCallbackInfo adapterCb{};
    adapterCb.mode = WGPUCallbackMode_AllowSpontaneous;
    adapterCb.callback = [](WGPURequestAdapterStatus status, WGPUAdapter a,
                            WGPUStringView msg, void *u1, void *u2)
    {
        if (status != WGPURequestAdapterStatus_Success)
        {
            fprintf(stderr, "  requestAdapter failed (status=%d): %.*s\n",
                    static_cast<int>(status),
                    msg.data ? static_cast<int>(msg.length) : 0,
                    msg.data ? msg.data : "");
        }
        *static_cast<WGPUAdapter *>(u1) = (status == WGPURequestAdapterStatus_Success) ? a : nullptr;
    };
    adapterCb.userdata1 = &adapter;
    wgpuInstanceRequestAdapter(instance, nullptr, adapterCb);
    CHECK(adapter != nullptr, "requestAdapter succeeds");

    if (adapter)
    {
        WGPUAdapterInfo info{};
        wgpuAdapterGetInfo(adapter, &info);
        printf("  GPU: %.*s  vendor: %.*s  backend: %s  type: %d\n",
               static_cast<int>(info.device.length), info.device.data,
               static_cast<int>(info.vendor.length), info.vendor.data,
               BackendName(info.backendType), static_cast<int>(info.adapterType));
        wgpuAdapterInfoFreeMembers(info);
    }

    // 3. Device + Queue

    printf("\n--- 3. Device ---\n");

    WGPUDevice device = nullptr;
    WGPUUncapturedErrorCallbackInfo errCb{};
    errCb.callback = uncapturedError;
    WGPUDeviceDescriptor devDesc{};
    devDesc.uncapturedErrorCallbackInfo = errCb;
    devDesc.label = {nullptr, WGPU_STRLEN};

    WGPURequestDeviceCallbackInfo devCb{};
    devCb.mode = WGPUCallbackMode_AllowSpontaneous;
    devCb.callback = [](WGPURequestDeviceStatus status, WGPUDevice d,
                        WGPUStringView msg, void *u1, void *u2)
    {
        (void)msg;
        *static_cast<WGPUDevice *>(u1) = (status == WGPURequestDeviceStatus_Success) ? d : nullptr;
    };
    devCb.userdata1 = &device;
    wgpuAdapterRequestDevice(adapter, &devDesc, devCb);
    CHECK(device != nullptr, "requestDevice succeeds");

    WGPUQueue queue = device ? wgpuDeviceGetQueue(device) : nullptr;
    CHECK(queue != nullptr, "device has a queue");

    if (!device || !queue)
    {
        fprintf(stderr, "Cannot proceed without device/queue.\n");
        pe::RHII.Destroy();
        SDL_DestroyWindow(window);
        SDL_Quit();
        return 1;
    }

    auto finish = [&]()
    {
        wgpuQueueRelease(queue);
        wgpuDeviceRelease(device);
        wgpuAdapterRelease(adapter);
        wgpuInstanceRelease(instance);
        printf("  All WebGPU objects released.\n");

        pe::RHII.WaitDeviceIdle();
        pe::RHII.Destroy();
        SDL_DestroyWindow(window);
        SDL_Quit();

        printf("\n=== %s (%d error%s) ===\n",
               g_errors == 0 ? "ALL PASSED" : "FAILED",
               g_errors, g_errors == 1 ? "" : "s");
        return g_errors == 0 ? 0 : 1;
    };

    for (int i = 1; i < argc; ++i)
    {
        const char *test = pwgpu::test::GetOptionValue(argv[i], "--case=");
        if (!test)
            continue;

        if (std::strcmp(test, "surface") == 0)
            RunWindowsHwndSurfaceTest(instance, adapter, device, queue);
        else if (std::strcmp(test, "slices") == 0)
            RunArrayedSlice2dSrvTests(instance, adapter, device, queue);
        else if (std::strcmp(test, "indirect") == 0)
            RunIndirectFirstInstanceDefaultDeviceTest(instance, adapter, device, queue);
        else
        {
            fprintf(stderr, "Unknown smoke case: %s\n", test);
            ++g_errors;
        }

        wgpuDeviceDestroy(device);
        return finish();
    }

    // 4. Buffers

    printf("\n--- 4. Buffers ---\n");

    const uint32_t kCount = 64;
    const uint64_t kBufSize = kCount * sizeof(uint32_t);
    const uint64_t kInputBufSize = kBufSize * 2;

    WGPUBufferDescriptor inDesc{};
    inDesc.label = {"input", WGPU_STRLEN};
    inDesc.size = kInputBufSize;
    inDesc.usage = WGPUBufferUsage_Storage | WGPUBufferUsage_CopySrc;
    inDesc.mappedAtCreation = WGPU_TRUE;
    WGPUBuffer inputBuf = wgpuDeviceCreateBuffer(device, &inDesc);
    CHECK(inputBuf != nullptr, "input buffer created");

    {
        void *mapped = wgpuBufferGetMappedRange(inputBuf, 0, kInputBufSize);
        CHECK(mapped != nullptr, "input buffer mapped range");
        if (mapped)
        {
            auto *p = static_cast<uint32_t *>(mapped);
            for (uint32_t i = 0; i < kCount; i++)
            {
                p[i] = i + 1;
                p[kCount + i] = 1000 + i;
            }
        }
        wgpuBufferUnmap(inputBuf);
    }

    WGPUBufferDescriptor outDesc{};
    outDesc.label = {"output", WGPU_STRLEN};
    outDesc.size = kBufSize;
    outDesc.usage = WGPUBufferUsage_Storage | WGPUBufferUsage_CopyDst | WGPUBufferUsage_CopySrc;
    WGPUBuffer outputBuf = wgpuDeviceCreateBuffer(device, &outDesc);
    CHECK(outputBuf != nullptr, "output buffer created");

    WGPUBufferDescriptor readDesc{};
    readDesc.label = {"readback", WGPU_STRLEN};
    readDesc.size = kBufSize;
    readDesc.usage = WGPUBufferUsage_MapRead | WGPUBufferUsage_CopyDst;
    WGPUBuffer readbackBuf = wgpuDeviceCreateBuffer(device, &readDesc);
    CHECK(readbackBuf != nullptr, "readback buffer created");

    // 5. Bind Group Layout + Pipeline Layout

    printf("\n--- 5. Bind Group Layout + Pipeline Layout ---\n");

    WGPUBindGroupLayoutEntry bglEntries[2] = {};
    bglEntries[0].binding = 0;
    bglEntries[0].visibility = WGPUShaderStage_Compute;
    // SPIR-V variable at (set=0, binding=0) has no NonWritable decoration,
    // so per W3C §17.2 it must be matched by a read-write storage entry.
    bglEntries[0].buffer.type = WGPUBufferBindingType_Storage;
    bglEntries[0].buffer.minBindingSize = kBufSize;

    bglEntries[1].binding = 1;
    bglEntries[1].visibility = WGPUShaderStage_Compute;
    bglEntries[1].buffer.type = WGPUBufferBindingType_Storage;
    bglEntries[1].buffer.minBindingSize = kBufSize;

    WGPUBindGroupLayoutDescriptor bglDesc{};
    bglDesc.label = {"compute_bgl", WGPU_STRLEN};
    bglDesc.entryCount = 2;
    bglDesc.entries = bglEntries;
    WGPUBindGroupLayout bgl = wgpuDeviceCreateBindGroupLayout(device, &bglDesc);
    CHECK(bgl != nullptr, "bind group layout created");

    WGPUPipelineLayoutDescriptor plDesc{};
    plDesc.label = {"compute_pl", WGPU_STRLEN};
    plDesc.bindGroupLayoutCount = 1;
    plDesc.bindGroupLayouts = &bgl;
    WGPUPipelineLayout pipelineLayout = wgpuDeviceCreatePipelineLayout(device, &plDesc);
    CHECK(pipelineLayout != nullptr, "pipeline layout created");

    // 6. Shader Module (SPIR-V)

    printf("\n--- 6. Shader Module ---\n");

    WGPUShaderSourceSPIRV spirvSource{};
    spirvSource.chain.sType = WGPUSType_ShaderSourceSPIRV;
    spirvSource.code = kDoubleShaderSpirv;
    spirvSource.codeSize = static_cast<uint32_t>(kDoubleShaderSpirvSize);

    WGPUShaderModuleDescriptor smDesc{};
    smDesc.label = {"double_shader", WGPU_STRLEN};
    smDesc.nextInChain = &spirvSource.chain;
    WGPUShaderModule shaderModule = wgpuDeviceCreateShaderModule(device, &smDesc);
    CHECK(shaderModule != nullptr, "shader module created");

    // 7. Compute Pipeline

    printf("\n--- 7. Compute Pipeline ---\n");

    WGPUComputePipelineDescriptor cpDesc{};
    cpDesc.label = {"double_pipeline", WGPU_STRLEN};
    cpDesc.layout = pipelineLayout;
    cpDesc.compute.module = shaderModule;
    cpDesc.compute.entryPoint = {"main", WGPU_STRLEN};
    const int errorsBeforeComputePipeline = g_errors;
    WGPUComputePipeline computePipeline = wgpuDeviceCreateComputePipeline(device, &cpDesc);
    if (g_errors == errorsBeforeComputePipeline)
        CHECK(computePipeline != nullptr, "compute pipeline created");

    if (g_errors > 0)
    {
        fprintf(stderr, "Stopping after compute pipeline creation error.\n");
        wgpuDeviceDestroy(device);
        if (computePipeline)
            wgpuComputePipelineRelease(computePipeline);
        wgpuShaderModuleRelease(shaderModule);
        wgpuPipelineLayoutRelease(pipelineLayout);
        wgpuBindGroupLayoutRelease(bgl);
        wgpuBufferRelease(readbackBuf);
        wgpuBufferRelease(outputBuf);
        wgpuBufferRelease(inputBuf);
        wgpuQueueRelease(queue);
        wgpuDeviceRelease(device);
        wgpuAdapterRelease(adapter);
        wgpuInstanceRelease(instance);
        pe::RHII.WaitDeviceIdle();
        pe::RHII.Destroy();
        SDL_DestroyWindow(window);
        SDL_Quit();
        return 1;
    }

    // 8. Bind Group

    printf("\n--- 8. Bind Group ---\n");

    WGPUBindGroupEntry bgEntries[2] = {};
    bgEntries[0].binding = 0;
    bgEntries[0].buffer = inputBuf;
    bgEntries[0].offset = 0;
    bgEntries[0].size = kBufSize;

    bgEntries[1].binding = 1;
    bgEntries[1].buffer = outputBuf;
    bgEntries[1].offset = 0;
    bgEntries[1].size = kBufSize;

    WGPUBindGroupDescriptor bgDesc{};
    bgDesc.label = {"compute_bg", WGPU_STRLEN};
    bgDesc.layout = bgl;
    bgDesc.entryCount = 2;
    bgDesc.entries = bgEntries;
    WGPUBindGroup bindGroup = wgpuDeviceCreateBindGroup(device, &bgDesc);
    CHECK(bindGroup != nullptr, "bind group created");

    // 9. Command Encoding + Dispatch

    printf("\n--- 9. Command Encoding + Dispatch ---\n");

    WGPUCommandEncoderDescriptor ceDesc{};
    ceDesc.label = {"smoke_encoder", WGPU_STRLEN};
    WGPUCommandEncoder encoder = wgpuDeviceCreateCommandEncoder(device, &ceDesc);
    CHECK(encoder != nullptr, "command encoder created");

    WGPUComputePassDescriptor passDesc{};
    passDesc.label = {"smoke_compute_pass", WGPU_STRLEN};
    WGPUComputePassEncoder computePass = wgpuCommandEncoderBeginComputePass(encoder, &passDesc);
    CHECK(computePass != nullptr, "compute pass begun");

    wgpuComputePassEncoderSetPipeline(computePass, computePipeline);
    wgpuComputePassEncoderSetBindGroup(computePass, 0, bindGroup, 0, nullptr);
    wgpuComputePassEncoderDispatchWorkgroups(computePass, 1, 1, 1);
    wgpuComputePassEncoderEnd(computePass);

    wgpuCommandEncoderCopyBufferToBuffer(encoder, outputBuf, 0, readbackBuf, 0, kBufSize);

    WGPUCommandBufferDescriptor cbDesc{};
    cbDesc.label = {"smoke_cmdbuf", WGPU_STRLEN};
    WGPUCommandBuffer cmdBuf = wgpuCommandEncoderFinish(encoder, &cbDesc);
    CHECK(cmdBuf != nullptr, "command buffer finished");

    // 10. Queue Submit

    printf("\n--- 10. Queue Submit ---\n");
    fflush(stdout);

    printf("  Submitting...\n");
    fflush(stdout);
    wgpuQueueSubmit(queue, 1, &cmdBuf);
    printf("  Queue submit completed.\n");
    fflush(stdout);

    // 11. Readback + Verify

    printf("\n--- 11. Readback + Verify ---\n");

    bool mapDone = false;
    WGPUBufferMapCallbackInfo mapCb{};
    mapCb.mode = WGPUCallbackMode_AllowProcessEvents;
    mapCb.callback = [](WGPUMapAsyncStatus status, WGPUStringView msg,
                        void *u1, void *u2)
    {
        (void)msg;
        (void)u2;
        *static_cast<bool *>(u1) = (status == WGPUMapAsyncStatus_Success);
    };
    mapCb.userdata1 = &mapDone;
    WGPUFuture mapFuture = wgpuBufferMapAsync(readbackBuf, WGPUMapMode_Read, 0, kBufSize, mapCb);
    WGPUFutureWaitInfo waitInfo{mapFuture, WGPU_FALSE};
    wgpuInstanceWaitAny(instance, 1, &waitInfo, UINT64_MAX);
    CHECK(mapDone, "readback buffer map succeeded");

    if (mapDone)
    {
        const void *data = wgpuBufferGetConstMappedRange(readbackBuf, 0, kBufSize);
        CHECK(data != nullptr, "readback mapped range non-null");

        if (data)
        {
            const auto *results = static_cast<const uint32_t *>(data);
            bool allCorrect = true;
            for (uint32_t i = 0; i < kCount; i++)
            {
                uint32_t expected = (i + 1) * 2;
                if (results[i] != expected)
                {
                    fprintf(stderr, "  MISMATCH at [%u]: got %u, expected %u\n",
                            i, results[i], expected);
                    allCorrect = false;
                }
            }
            CHECK(allCorrect, "all 64 output values are input*2");
        }
    }
    wgpuBufferUnmap(readbackBuf);

    // 12. Dynamic offset bind group

    printf("\n--- 12. Dynamic Offset Bind Group ---\n");

    WGPUBindGroupLayoutEntry dynBglEntries[2] = {};
    dynBglEntries[0].binding = 0;
    dynBglEntries[0].visibility = WGPUShaderStage_Compute;
    dynBglEntries[0].buffer.type = WGPUBufferBindingType_Storage;
    dynBglEntries[0].buffer.hasDynamicOffset = WGPU_TRUE;
    dynBglEntries[0].buffer.minBindingSize = kBufSize;

    dynBglEntries[1].binding = 1;
    dynBglEntries[1].visibility = WGPUShaderStage_Compute;
    dynBglEntries[1].buffer.type = WGPUBufferBindingType_Storage;
    dynBglEntries[1].buffer.minBindingSize = kBufSize;

    WGPUBindGroupLayoutDescriptor dynBglDesc{};
    dynBglDesc.label = {"dynamic_compute_bgl", WGPU_STRLEN};
    dynBglDesc.entryCount = 2;
    dynBglDesc.entries = dynBglEntries;
    WGPUBindGroupLayout dynBgl = wgpuDeviceCreateBindGroupLayout(device, &dynBglDesc);
    CHECK(dynBgl != nullptr, "dynamic bind group layout created");

    WGPUPipelineLayoutDescriptor dynPlDesc{};
    dynPlDesc.label = {"dynamic_compute_pl", WGPU_STRLEN};
    dynPlDesc.bindGroupLayoutCount = 1;
    dynPlDesc.bindGroupLayouts = &dynBgl;
    WGPUPipelineLayout dynPipelineLayout = wgpuDeviceCreatePipelineLayout(device, &dynPlDesc);
    CHECK(dynPipelineLayout != nullptr, "dynamic pipeline layout created");

    WGPUComputePipelineDescriptor dynCpDesc{};
    dynCpDesc.label = {"dynamic_double_pipeline", WGPU_STRLEN};
    dynCpDesc.layout = dynPipelineLayout;
    dynCpDesc.compute.module = shaderModule;
    dynCpDesc.compute.entryPoint = {"main", WGPU_STRLEN};
    const int errorsBeforeDynamicPipeline = g_errors;
    WGPUComputePipeline dynComputePipeline = wgpuDeviceCreateComputePipeline(device, &dynCpDesc);
    if (g_errors == errorsBeforeDynamicPipeline)
        CHECK(dynComputePipeline != nullptr, "dynamic compute pipeline created");

    WGPUBindGroupEntry dynBgEntries[2] = {};
    dynBgEntries[0].binding = 0;
    dynBgEntries[0].buffer = inputBuf;
    dynBgEntries[0].offset = 0;
    dynBgEntries[0].size = kBufSize;

    dynBgEntries[1].binding = 1;
    dynBgEntries[1].buffer = outputBuf;
    dynBgEntries[1].offset = 0;
    dynBgEntries[1].size = kBufSize;

    WGPUBindGroupDescriptor dynBgDesc{};
    dynBgDesc.label = {"dynamic_compute_bg", WGPU_STRLEN};
    dynBgDesc.layout = dynBgl;
    dynBgDesc.entryCount = 2;
    dynBgDesc.entries = dynBgEntries;
    WGPUBindGroup dynBindGroup = wgpuDeviceCreateBindGroup(device, &dynBgDesc);
    CHECK(dynBindGroup != nullptr, "dynamic bind group created");

    if (dynComputePipeline && dynBindGroup)
    {
        WGPUCommandEncoderDescriptor dynCeDesc{};
        dynCeDesc.label = {"dynamic_smoke_encoder", WGPU_STRLEN};
        WGPUCommandEncoder dynEncoder = wgpuDeviceCreateCommandEncoder(device, &dynCeDesc);
        CHECK(dynEncoder != nullptr, "dynamic command encoder created");

        WGPUComputePassDescriptor dynPassDesc{};
        dynPassDesc.label = {"dynamic_smoke_compute_pass", WGPU_STRLEN};
        WGPUComputePassEncoder dynPass =
            dynEncoder ? wgpuCommandEncoderBeginComputePass(dynEncoder, &dynPassDesc) : nullptr;
        CHECK(dynPass != nullptr, "dynamic compute pass begun");

        if (dynPass)
        {
            const uint32_t dynamicOffset = static_cast<uint32_t>(kBufSize);
            wgpuComputePassEncoderSetPipeline(dynPass, dynComputePipeline);
            wgpuComputePassEncoderSetBindGroup(dynPass, 0, dynBindGroup, 1, &dynamicOffset);
            wgpuComputePassEncoderDispatchWorkgroups(dynPass, 1, 1, 1);
            wgpuComputePassEncoderEnd(dynPass);
        }

        if (dynEncoder)
            wgpuCommandEncoderCopyBufferToBuffer(dynEncoder, outputBuf, 0, readbackBuf, 0, kBufSize);

        WGPUCommandBufferDescriptor dynCbDesc{};
        dynCbDesc.label = {"dynamic_smoke_cmdbuf", WGPU_STRLEN};
        WGPUCommandBuffer dynCmdBuf =
            dynEncoder ? wgpuCommandEncoderFinish(dynEncoder, &dynCbDesc) : nullptr;
        CHECK(dynCmdBuf != nullptr, "dynamic command buffer finished");

        if (dynCmdBuf)
        {
            wgpuQueueSubmit(queue, 1, &dynCmdBuf);

            mapDone = false;
            WGPUFuture dynMapFuture =
                wgpuBufferMapAsync(readbackBuf, WGPUMapMode_Read, 0, kBufSize, mapCb);
            WGPUFutureWaitInfo dynWaitInfo{dynMapFuture, WGPU_FALSE};
            wgpuInstanceWaitAny(instance, 1, &dynWaitInfo, UINT64_MAX);
            CHECK(mapDone, "dynamic readback buffer map succeeded");

            if (mapDone)
            {
                const void *data = wgpuBufferGetConstMappedRange(readbackBuf, 0, kBufSize);
                CHECK(data != nullptr, "dynamic readback mapped range non-null");

                if (data)
                {
                    const auto *results = static_cast<const uint32_t *>(data);
                    bool allCorrect = true;
                    for (uint32_t i = 0; i < kCount; i++)
                    {
                        uint32_t expected = (1000 + i) * 2;
                        if (results[i] != expected)
                        {
                            fprintf(stderr,
                                    "  DYNAMIC MISMATCH at [%u]: got %u, expected %u\n",
                                    i, results[i], expected);
                            allCorrect = false;
                        }
                    }
                    CHECK(allCorrect, "dynamic offset selects second input slice");
                }
            }
            wgpuBufferUnmap(readbackBuf);
        }

        if (dynCmdBuf)
            wgpuCommandBufferRelease(dynCmdBuf);
        if (dynPass)
            wgpuComputePassEncoderRelease(dynPass);
        if (dynEncoder)
            wgpuCommandEncoderRelease(dynEncoder);
    }

    if (dynBindGroup)
        wgpuBindGroupRelease(dynBindGroup);
    if (dynComputePipeline)
        wgpuComputePipelineRelease(dynComputePipeline);
    if (dynPipelineLayout)
        wgpuPipelineLayoutRelease(dynPipelineLayout);
    if (dynBgl)
        wgpuBindGroupLayoutRelease(dynBgl);

    // 13. 3D color attachment depthSlice

    printf("\n--- 13. 3D Color Attachment depthSlice ---\n");

    WGPUTextureDescriptor tex3dDesc{};
    tex3dDesc.label = {"color_attachment_3d", WGPU_STRLEN};
    tex3dDesc.usage = WGPUTextureUsage_RenderAttachment;
    tex3dDesc.dimension = WGPUTextureDimension_3D;
    tex3dDesc.size = {2, 2, 4};
    tex3dDesc.format = WGPUTextureFormat_RGBA8Unorm;
    tex3dDesc.mipLevelCount = 1;
    tex3dDesc.sampleCount = 1;
    WGPUTexture tex3d = wgpuDeviceCreateTexture(device, &tex3dDesc);
    CHECK(tex3d != nullptr, "3D render attachment texture created");

    WGPUTextureViewDescriptor view3dDesc{};
    view3dDesc.label = {"color_attachment_3d_view", WGPU_STRLEN};
    view3dDesc.format = WGPUTextureFormat_RGBA8Unorm;
    view3dDesc.dimension = WGPUTextureViewDimension_3D;
    view3dDesc.aspect = WGPUTextureAspect_All;
    view3dDesc.baseMipLevel = 0;
    view3dDesc.mipLevelCount = 1;
    view3dDesc.baseArrayLayer = 0;
    view3dDesc.arrayLayerCount = 1;
    view3dDesc.usage = WGPUTextureUsage_RenderAttachment;
    WGPUTextureView view3d = tex3d ? wgpuTextureCreateView(tex3d, &view3dDesc) : nullptr;
    CHECK(view3d != nullptr, "3D render attachment view created");

    WGPUCommandBuffer pass3dCmdBuf = nullptr;
    if (view3d)
    {
        const int errorsBefore3d = g_errors;

        WGPUCommandEncoderDescriptor pass3dEncoderDesc{};
        pass3dEncoderDesc.label = {"depth_slice_encoder", WGPU_STRLEN};
        WGPUCommandEncoder pass3dEncoder = wgpuDeviceCreateCommandEncoder(device, &pass3dEncoderDesc);
        CHECK(pass3dEncoder != nullptr, "3D depthSlice command encoder created");

        WGPURenderPassColorAttachment color3d{};
        color3d.view = view3d;
        color3d.depthSlice = 2;
        color3d.loadOp = WGPULoadOp_Clear;
        color3d.storeOp = WGPUStoreOp_Store;
        color3d.clearValue = {0.25, 0.5, 0.75, 1.0};

        WGPURenderPassDescriptor pass3dDesc{};
        pass3dDesc.label = {"depth_slice_render_pass", WGPU_STRLEN};
        pass3dDesc.colorAttachmentCount = 1;
        pass3dDesc.colorAttachments = &color3d;
        WGPURenderPassEncoder pass3d =
            pass3dEncoder ? wgpuCommandEncoderBeginRenderPass(pass3dEncoder, &pass3dDesc) : nullptr;
        CHECK(pass3d != nullptr, "3D depthSlice render pass begun");

        if (pass3d)
        {
            CHECK(!pass3d->ownedSliceViews.empty(), "3D depthSlice owns a slice attachment view");
            if (!pass3d->ownedSliceViews.empty())
            {
                const pe::ImageViewDesc &sliceDesc = pass3d->ownedSliceViews.front()->GetDesc();
                CHECK(sliceDesc.baseMipLevel == 0, "3D depthSlice view targets mip 0");
                CHECK(sliceDesc.baseArrayLayer == 2, "3D depthSlice view targets slice 2");
                CHECK(sliceDesc.layerCount == 1, "3D depthSlice view targets one slice");
#if defined(PE_WIN32)
                if (pe::RHII.GetApi() == PE_GRAPHICS_API_DX12)
                {
                    CHECK(pe::Dx12ImageViewImpl::From(pass3d->ownedSliceViews.front())->GetKind() ==
                              pe::Dx12ImageViewKind::Rtv,
                          "DX12 3D depthSlice view is an RTV");
                }
#endif
            }
            wgpuRenderPassEncoderEnd(pass3d);
        }

        WGPUCommandBufferDescriptor pass3dCbDesc{};
        pass3dCbDesc.label = {"depth_slice_cmd", WGPU_STRLEN};
        pass3dCmdBuf = pass3dEncoder ? wgpuCommandEncoderFinish(pass3dEncoder, &pass3dCbDesc) : nullptr;
        CHECK(pass3dCmdBuf != nullptr, "3D depthSlice command buffer finished");
        CHECK(g_errors == errorsBefore3d, "3D depthSlice pass encoded without validation errors");

        if (pass3d)
            wgpuRenderPassEncoderRelease(pass3d);
        if (pass3dEncoder)
            wgpuCommandEncoderRelease(pass3dEncoder);
    }

    if (pass3dCmdBuf)
    {
        wgpuQueueSubmit(queue, 1, &pass3dCmdBuf);
        wgpuCommandBufferRelease(pass3dCmdBuf);
    }

    if (view3d)
        wgpuTextureViewRelease(view3d);
    if (tex3d)
        wgpuTextureRelease(tex3d);

    // 14. Sampled/storage-only texture zero init

    printf("\n--- 14. Sampled/Storage Texture Zero Init ---\n");

    WGPUTextureDescriptor sampledZeroDesc{};
    sampledZeroDesc.label = {"zero_init_sampled", WGPU_STRLEN};
    sampledZeroDesc.usage = WGPUTextureUsage_TextureBinding;
    sampledZeroDesc.dimension = WGPUTextureDimension_2D;
    sampledZeroDesc.size = {2, 2, 1};
    sampledZeroDesc.format = WGPUTextureFormat_RGBA8Unorm;
    sampledZeroDesc.mipLevelCount = 1;
    sampledZeroDesc.sampleCount = 1;
    WGPUTexture sampledZeroTex = wgpuDeviceCreateTexture(device, &sampledZeroDesc);
    CHECK(sampledZeroTex != nullptr, "sampled-only zero-init texture created");

    WGPUTextureViewDescriptor sampledZeroViewDesc{};
    sampledZeroViewDesc.label = {"zero_init_sampled_view", WGPU_STRLEN};
    sampledZeroViewDesc.format = WGPUTextureFormat_RGBA8Unorm;
    sampledZeroViewDesc.dimension = WGPUTextureViewDimension_2D;
    sampledZeroViewDesc.aspect = WGPUTextureAspect_All;
    sampledZeroViewDesc.baseMipLevel = 0;
    sampledZeroViewDesc.mipLevelCount = 1;
    sampledZeroViewDesc.baseArrayLayer = 0;
    sampledZeroViewDesc.arrayLayerCount = 1;
    sampledZeroViewDesc.usage = WGPUTextureUsage_TextureBinding;
    WGPUTextureView sampledZeroView =
        sampledZeroTex ? wgpuTextureCreateView(sampledZeroTex, &sampledZeroViewDesc) : nullptr;
    CHECK(sampledZeroView != nullptr, "sampled-only zero-init view created");

    WGPUTextureDescriptor storageZeroDesc{};
    storageZeroDesc.label = {"zero_init_storage", WGPU_STRLEN};
    storageZeroDesc.usage = WGPUTextureUsage_StorageBinding;
    storageZeroDesc.dimension = WGPUTextureDimension_2D;
    storageZeroDesc.size = {2, 2, 1};
    storageZeroDesc.format = WGPUTextureFormat_R32Uint;
    storageZeroDesc.mipLevelCount = 1;
    storageZeroDesc.sampleCount = 1;
    WGPUTexture storageZeroTex = wgpuDeviceCreateTexture(device, &storageZeroDesc);
    CHECK(storageZeroTex != nullptr, "storage-only zero-init texture created");

    WGPUTextureViewDescriptor storageZeroViewDesc{};
    storageZeroViewDesc.label = {"zero_init_storage_view", WGPU_STRLEN};
    storageZeroViewDesc.format = WGPUTextureFormat_R32Uint;
    storageZeroViewDesc.dimension = WGPUTextureViewDimension_2D;
    storageZeroViewDesc.aspect = WGPUTextureAspect_All;
    storageZeroViewDesc.baseMipLevel = 0;
    storageZeroViewDesc.mipLevelCount = 1;
    storageZeroViewDesc.baseArrayLayer = 0;
    storageZeroViewDesc.arrayLayerCount = 1;
    storageZeroViewDesc.usage = WGPUTextureUsage_StorageBinding;
    WGPUTextureView storageZeroView =
        storageZeroTex ? wgpuTextureCreateView(storageZeroTex, &storageZeroViewDesc) : nullptr;
    CHECK(storageZeroView != nullptr, "storage-only zero-init view created");

    const char *zeroInitWgsl = R"(
@group(0) @binding(0) var sampled_tex: texture_2d<f32>;
@group(0) @binding(1) var storage_tex: texture_storage_2d<r32uint, read_write>;
@group(0) @binding(2) var<storage, read_write> result: array<u32>;

@compute @workgroup_size(1)
fn main() {
    let sampled_value = textureLoad(sampled_tex, vec2<i32>(0, 0), 0);
    let storage_value = textureLoad(storage_tex, vec2<i32>(0, 0));
    result[0] = select(0u, 1u, all(sampled_value == vec4<f32>(0.0, 0.0, 0.0, 0.0)));
    result[1] = select(0u, 1u, storage_value.x == 0u);
}
)";

    WGPUShaderSourceWGSL zeroInitSource{};
    zeroInitSource.chain.sType = WGPUSType_ShaderSourceWGSL;
    zeroInitSource.code = {zeroInitWgsl, WGPU_STRLEN};

    WGPUShaderModuleDescriptor zeroInitShaderDesc{};
    zeroInitShaderDesc.label = {"zero_init_shader", WGPU_STRLEN};
    zeroInitShaderDesc.nextInChain = &zeroInitSource.chain;
    WGPUShaderModule zeroInitShader = wgpuDeviceCreateShaderModule(device, &zeroInitShaderDesc);
    CHECK(zeroInitShader != nullptr, "zero-init shader module created");

    WGPUBindGroupLayoutEntry zeroInitEntries[3] = {};
    zeroInitEntries[0].binding = 0;
    zeroInitEntries[0].visibility = WGPUShaderStage_Compute;
    zeroInitEntries[0].texture.sampleType = WGPUTextureSampleType_Float;
    zeroInitEntries[0].texture.viewDimension = WGPUTextureViewDimension_2D;

    zeroInitEntries[1].binding = 1;
    zeroInitEntries[1].visibility = WGPUShaderStage_Compute;
    zeroInitEntries[1].storageTexture.access = WGPUStorageTextureAccess_ReadWrite;
    zeroInitEntries[1].storageTexture.format = WGPUTextureFormat_R32Uint;
    zeroInitEntries[1].storageTexture.viewDimension = WGPUTextureViewDimension_2D;

    zeroInitEntries[2].binding = 2;
    zeroInitEntries[2].visibility = WGPUShaderStage_Compute;
    zeroInitEntries[2].buffer.type = WGPUBufferBindingType_Storage;
    zeroInitEntries[2].buffer.minBindingSize = sizeof(uint32_t) * 2;

    WGPUBindGroupLayoutDescriptor zeroInitBglDesc{};
    zeroInitBglDesc.label = {"zero_init_bgl", WGPU_STRLEN};
    zeroInitBglDesc.entryCount = 3;
    zeroInitBglDesc.entries = zeroInitEntries;
    WGPUBindGroupLayout zeroInitBgl = wgpuDeviceCreateBindGroupLayout(device, &zeroInitBglDesc);
    CHECK(zeroInitBgl != nullptr, "zero-init bind group layout created");

    WGPUPipelineLayoutDescriptor zeroInitPlDesc{};
    zeroInitPlDesc.label = {"zero_init_pl", WGPU_STRLEN};
    zeroInitPlDesc.bindGroupLayoutCount = 1;
    zeroInitPlDesc.bindGroupLayouts = &zeroInitBgl;
    WGPUPipelineLayout zeroInitPipelineLayout =
        zeroInitBgl ? wgpuDeviceCreatePipelineLayout(device, &zeroInitPlDesc) : nullptr;
    CHECK(zeroInitPipelineLayout != nullptr, "zero-init pipeline layout created");

    WGPUComputePipelineDescriptor zeroInitCpDesc{};
    zeroInitCpDesc.label = {"zero_init_pipeline", WGPU_STRLEN};
    zeroInitCpDesc.layout = zeroInitPipelineLayout;
    zeroInitCpDesc.compute.module = zeroInitShader;
    zeroInitCpDesc.compute.entryPoint = {"main", WGPU_STRLEN};
    const int errorsBeforeZeroInitPipeline = g_errors;
    WGPUComputePipeline zeroInitPipeline =
        (zeroInitShader && zeroInitPipelineLayout)
            ? wgpuDeviceCreateComputePipeline(device, &zeroInitCpDesc)
            : nullptr;
    if (g_errors == errorsBeforeZeroInitPipeline)
        CHECK(zeroInitPipeline != nullptr, "zero-init compute pipeline created");

    WGPUBindGroupEntry zeroInitBgEntries[3] = {};
    zeroInitBgEntries[0].binding = 0;
    zeroInitBgEntries[0].textureView = sampledZeroView;
    zeroInitBgEntries[1].binding = 1;
    zeroInitBgEntries[1].textureView = storageZeroView;
    zeroInitBgEntries[2].binding = 2;
    zeroInitBgEntries[2].buffer = outputBuf;
    zeroInitBgEntries[2].offset = 0;
    zeroInitBgEntries[2].size = sizeof(uint32_t) * 2;

    WGPUBindGroupDescriptor zeroInitBgDesc{};
    zeroInitBgDesc.label = {"zero_init_bg", WGPU_STRLEN};
    zeroInitBgDesc.layout = zeroInitBgl;
    zeroInitBgDesc.entryCount = 3;
    zeroInitBgDesc.entries = zeroInitBgEntries;
    WGPUBindGroup zeroInitBindGroup =
        (zeroInitBgl && sampledZeroView && storageZeroView)
            ? wgpuDeviceCreateBindGroup(device, &zeroInitBgDesc)
            : nullptr;
    CHECK(zeroInitBindGroup != nullptr, "zero-init bind group created");

    if (zeroInitPipeline && zeroInitBindGroup)
    {
        WGPUCommandEncoderDescriptor zeroInitCeDesc{};
        zeroInitCeDesc.label = {"zero_init_encoder", WGPU_STRLEN};
        WGPUCommandEncoder zeroInitEncoder = wgpuDeviceCreateCommandEncoder(device, &zeroInitCeDesc);
        CHECK(zeroInitEncoder != nullptr, "zero-init command encoder created");

        WGPUComputePassDescriptor zeroInitPassDesc{};
        zeroInitPassDesc.label = {"zero_init_pass", WGPU_STRLEN};
        WGPUComputePassEncoder zeroInitPass =
            zeroInitEncoder ? wgpuCommandEncoderBeginComputePass(zeroInitEncoder, &zeroInitPassDesc) : nullptr;
        CHECK(zeroInitPass != nullptr, "zero-init compute pass begun");

        if (zeroInitPass)
        {
            wgpuComputePassEncoderSetPipeline(zeroInitPass, zeroInitPipeline);
            wgpuComputePassEncoderSetBindGroup(zeroInitPass, 0, zeroInitBindGroup, 0, nullptr);
            wgpuComputePassEncoderDispatchWorkgroups(zeroInitPass, 1, 1, 1);
            wgpuComputePassEncoderEnd(zeroInitPass);
        }

        if (zeroInitEncoder)
            wgpuCommandEncoderCopyBufferToBuffer(zeroInitEncoder, outputBuf, 0, readbackBuf, 0, sizeof(uint32_t) * 2);

        WGPUCommandBufferDescriptor zeroInitCbDesc{};
        zeroInitCbDesc.label = {"zero_init_cmd", WGPU_STRLEN};
        WGPUCommandBuffer zeroInitCmdBuf =
            zeroInitEncoder ? wgpuCommandEncoderFinish(zeroInitEncoder, &zeroInitCbDesc) : nullptr;
        CHECK(zeroInitCmdBuf != nullptr, "zero-init command buffer finished");

        if (zeroInitCmdBuf)
        {
            wgpuQueueSubmit(queue, 1, &zeroInitCmdBuf);

            mapDone = false;
            WGPUFuture zeroInitMapFuture =
                wgpuBufferMapAsync(readbackBuf, WGPUMapMode_Read, 0, sizeof(uint32_t) * 2, mapCb);
            WGPUFutureWaitInfo zeroInitWaitInfo{zeroInitMapFuture, WGPU_FALSE};
            wgpuInstanceWaitAny(instance, 1, &zeroInitWaitInfo, UINT64_MAX);
            CHECK(mapDone, "zero-init readback buffer map succeeded");

            if (mapDone)
            {
                const void *data =
                    wgpuBufferGetConstMappedRange(readbackBuf, 0, sizeof(uint32_t) * 2);
                CHECK(data != nullptr, "zero-init readback mapped range non-null");

                if (data)
                {
                    const auto *results = static_cast<const uint32_t *>(data);
                    CHECK(results[0] == 1, "sampled-only texture reads as zero");
                    CHECK(results[1] == 1, "storage-only texture reads as zero");
                }
            }
            wgpuBufferUnmap(readbackBuf);
        }

        if (zeroInitCmdBuf)
            wgpuCommandBufferRelease(zeroInitCmdBuf);
        if (zeroInitPass)
            wgpuComputePassEncoderRelease(zeroInitPass);
        if (zeroInitEncoder)
            wgpuCommandEncoderRelease(zeroInitEncoder);
    }

    if (zeroInitBindGroup)
        wgpuBindGroupRelease(zeroInitBindGroup);
    if (zeroInitPipeline)
        wgpuComputePipelineRelease(zeroInitPipeline);
    if (zeroInitPipelineLayout)
        wgpuPipelineLayoutRelease(zeroInitPipelineLayout);
    if (zeroInitBgl)
        wgpuBindGroupLayoutRelease(zeroInitBgl);
    if (zeroInitShader)
        wgpuShaderModuleRelease(zeroInitShader);
    if (storageZeroView)
        wgpuTextureViewRelease(storageZeroView);
    if (storageZeroTex)
        wgpuTextureRelease(storageZeroTex);
    if (sampledZeroView)
        wgpuTextureViewRelease(sampledZeroView);
    if (sampledZeroTex)
        wgpuTextureRelease(sampledZeroTex);

    // 15. Multi-kind texture view descriptors

    printf("\n--- 15. Multi-kind Texture View ---\n");

    WGPUTextureDescriptor multiTexDesc{};
    multiTexDesc.label = {"multi_kind_texture", WGPU_STRLEN};
    multiTexDesc.usage = WGPUTextureUsage_TextureBinding |
                         WGPUTextureUsage_StorageBinding |
                         WGPUTextureUsage_RenderAttachment;
    multiTexDesc.dimension = WGPUTextureDimension_2D;
    multiTexDesc.size = {1, 1, 1};
    multiTexDesc.format = WGPUTextureFormat_RGBA8Unorm;
    multiTexDesc.mipLevelCount = 1;
    multiTexDesc.sampleCount = 1;
    WGPUTexture multiTex = wgpuDeviceCreateTexture(device, &multiTexDesc);
    CHECK(multiTex != nullptr, "multi-kind texture created");

    WGPUTextureViewDescriptor multiViewDesc{};
    multiViewDesc.label = {"multi_kind_view", WGPU_STRLEN};
    multiViewDesc.format = WGPUTextureFormat_RGBA8Unorm;
    multiViewDesc.dimension = WGPUTextureViewDimension_2D;
    multiViewDesc.aspect = WGPUTextureAspect_All;
    multiViewDesc.baseMipLevel = 0;
    multiViewDesc.mipLevelCount = 1;
    multiViewDesc.baseArrayLayer = 0;
    multiViewDesc.arrayLayerCount = 1;
    multiViewDesc.usage = multiTexDesc.usage;
    WGPUTextureView multiView = multiTex ? wgpuTextureCreateView(multiTex, &multiViewDesc) : nullptr;
    CHECK(multiView != nullptr, "multi-kind texture view created");

#if defined(PE_WIN32)
    if (pe::RHII.GetApi() == PE_GRAPHICS_API_DX12 && multiView)
    {
        pe::ImageView *srvView = pwgpu::TextureBindingImageView(multiView);
        pe::ImageView *uavView = pwgpu::StorageBindingImageView(multiView);
        pe::ImageView *rtvView = pwgpu::RenderAttachmentImageView(multiView);
        CHECK(srvView != nullptr, "DX12 multi-kind view has SRV descriptor");
        CHECK(uavView != nullptr, "DX12 multi-kind view has UAV descriptor");
        CHECK(rtvView != nullptr, "DX12 multi-kind view has RTV descriptor");
        CHECK(srvView != uavView && srvView != rtvView && uavView != rtvView,
              "DX12 multi-kind descriptors are distinct");
        if (srvView && uavView && rtvView)
        {
            CHECK(pe::Dx12ImageViewImpl::From(srvView)->GetKind() == pe::Dx12ImageViewKind::Srv,
                  "DX12 texture binding selects SRV");
            CHECK(pe::Dx12ImageViewImpl::From(uavView)->GetKind() == pe::Dx12ImageViewKind::Uav,
                  "DX12 storage binding selects UAV");
            CHECK(pe::Dx12ImageViewImpl::From(rtvView)->GetKind() == pe::Dx12ImageViewKind::Rtv,
                  "DX12 render attachment selects RTV");
        }
    }
#endif

    if (multiView)
        wgpuTextureViewRelease(multiView);
    if (multiTex)
        wgpuTextureRelease(multiTex);

    // 16-29C. Wave 1, Wave 2, Wave 5 & regression Vulkan + DX12 runtime verification tests

    RunCApiAndProcsTest(instance, adapter, device);
    RunImmediatesComputeTest(instance, device, queue);
    RunDispatchIndirectComputeTest(instance, device, queue);
    RunTextureCopyRoundTripTest(instance, device, queue);
    RunSparseRenderPassAndStencilMaskTest(instance, device, queue);
    RunDispatchIndirectValidationTest(instance, device, queue);
    RunStagedCopyTextureToBufferPaddingTest(instance, device, queue);
    RunDepthStencilLazyZeroAndCopyTest(instance, device, queue);
    RunSubgroupSnorm10AtomicVec2uTests(instance, adapter, device, queue);
    RunExternalTextureTest(instance, device, queue);
    RunWindowsHwndSurfaceTest(instance, adapter, device, queue);
    RunDepthStencilViewsSwizzleAndWriteTextureTest(instance, adapter, device, queue);
    RunArrayedSlice2dSrvTests(instance, adapter, device, queue);
    RunIndirectFirstInstanceDefaultDeviceTest(instance, adapter, device, queue);
    RunWgslDirectiveWhitespaceTest(device);
    RunMidPassBundleInputBufferBarrierTest(instance, device, queue);

    // 30. Cleanup

    printf("\n--- 30. Cleanup ---\n");

    wgpuDeviceDestroy(device);
    wgpuCommandBufferRelease(cmdBuf);
    wgpuComputePassEncoderRelease(computePass);
    wgpuCommandEncoderRelease(encoder);
    wgpuBindGroupRelease(bindGroup);
    wgpuComputePipelineRelease(computePipeline);
    wgpuShaderModuleRelease(shaderModule);
    wgpuPipelineLayoutRelease(pipelineLayout);
    wgpuBindGroupLayoutRelease(bgl);
    wgpuBufferRelease(readbackBuf);
    wgpuBufferRelease(outputBuf);
    wgpuBufferRelease(inputBuf);
    return finish();
}
