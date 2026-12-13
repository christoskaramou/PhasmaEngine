#include <webgpu/webgpu.h>
#include "API/GraphicsApiSelection.h"
#include "API/ImageView.h"
#include "API/RHI.h"
#include "RenderPass.h"
#include "Texture.h"
#include "Common/RunOptions.h"
#if defined(PE_WIN32)
#include "API/DX12/Dx12ImageViewImpl.h"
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
        printf("  GPU: %.*s  vendor: %.*s  backend: %s\n",
               static_cast<int>(info.device.length), info.device.data,
               static_cast<int>(info.vendor.length), info.vendor.data,
               BackendName(info.backendType));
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

    // 16-23. Wave 1, Wave 2 & regression Vulkan + DX12 runtime verification tests

    RunCApiAndProcsTest(instance, adapter, device);
    RunImmediatesComputeTest(instance, device, queue);
    RunDispatchIndirectComputeTest(instance, device, queue);
    RunTextureCopyRoundTripTest(instance, device, queue);
    RunSparseRenderPassAndStencilMaskTest(instance, device, queue);
    RunDispatchIndirectValidationTest(instance, device, queue);
    RunStagedCopyTextureToBufferPaddingTest(instance, device, queue);
    RunDepthStencilLazyZeroAndCopyTest(instance, device, queue);

    // 24. Cleanup

    printf("\n--- 24. Cleanup ---\n");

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
}
