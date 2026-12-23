/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * d3d12_check.exe - what a D3D12 game would see on this Vulkan device, through vkd3d-proton: the
 * feature level and the capability tiers it reports, whether reserved (tiled) resources of each kind
 * can be created, and whether a reserved buffer keeps data after its tiles are mapped to a heap.
 * Prints "INFO name = value" lines for capabilities, and PASS/FAIL/SKIP lines for the tests; exit 0 when no
 * FAIL. With -q only the FAIL lines and the summary are printed. Needs a D3D12 driver (vkd3d-proton's
 * d3d12.dll / d3d12core.dll, native); DXGI is not needed.
 *
 * Built with mingw-w64:  x86_64-w64-mingw32-gcc -O2 d3d12_check.c -o d3d12_check.exe -ld3d12 -ldxguid -luuid
 */
#define COBJMACROS
#define INITGUID
#include <windows.h>
#include <d3d12.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

static int fails, quiet;

static void info(const char *name, const char *fmt, ...)
{
    va_list ap;
    if (quiet) return;
    printf("INFO %s = ", name);
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    printf("\n");
}

static void result(int ok, const char *what, HRESULT hr)
{
    if (!ok) fails++;
    if (ok && quiet) return;
    printf("%s %s (0x%08lx)\n", ok ? "PASS" : "FAIL", what, (unsigned long)hr);
}

static ID3D12Device *dev;

static void caps(void)
{
    D3D12_FEATURE_DATA_D3D12_OPTIONS o = {0};
    D3D12_FEATURE_DATA_D3D12_OPTIONS1 o1 = {0};
    D3D12_FEATURE_DATA_D3D12_OPTIONS3 o3 = {0};
    D3D12_FEATURE_DATA_D3D12_OPTIONS4 o4 = {0};
    D3D12_FEATURE_DATA_D3D12_OPTIONS5 o5 = {0};
    D3D12_FEATURE_DATA_D3D12_OPTIONS6 o6 = {0};
    D3D12_FEATURE_DATA_D3D12_OPTIONS7 o7 = {0};
    D3D12_FEATURE_DATA_ARCHITECTURE1 ar = {0};
    D3D12_FEATURE_DATA_GPU_VIRTUAL_ADDRESS_SUPPORT va = {0};
    D3D12_FEATURE_DATA_SHADER_MODEL sm;
    D3D12_FEATURE_DATA_FEATURE_LEVELS fl;
    static const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_12_2, D3D_FEATURE_LEVEL_12_1,
        D3D_FEATURE_LEVEL_12_0, D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    int i;

    fl.NumFeatureLevels = 5; fl.pFeatureLevelsRequested = levels; fl.MaxSupportedFeatureLevel = 0;
    ID3D12Device_CheckFeatureSupport(dev, D3D12_FEATURE_FEATURE_LEVELS, &fl, sizeof(fl));
    info("max_feature_level", "0x%x", fl.MaxSupportedFeatureLevel);

    sm.HighestShaderModel = 0x6a; /* ask for more than any vkd3d has: it clamps */
    for (i = 0; i < 12 && FAILED(ID3D12Device_CheckFeatureSupport(dev, D3D12_FEATURE_SHADER_MODEL, &sm, sizeof(sm))); i++)
        sm.HighestShaderModel--;
    info("highest_shader_model", "0x%x", sm.HighestShaderModel);

    if (SUCCEEDED(ID3D12Device_CheckFeatureSupport(dev, D3D12_FEATURE_D3D12_OPTIONS, &o, sizeof(o))))
        info("options", "binding_tier=%d tiled_tier=%d conservative_raster=%d rovs=%d typed_uav_additional=%d "
             "logic_op=%d heap_tier=%d min_precision=0x%x", o.ResourceBindingTier, o.TiledResourcesTier,
             o.ConservativeRasterizationTier, o.ROVsSupported, o.TypedUAVLoadAdditionalFormats,
             o.OutputMergerLogicOp, o.ResourceHeapTier, o.MinPrecisionSupport);
    if (SUCCEEDED(ID3D12Device_CheckFeatureSupport(dev, D3D12_FEATURE_D3D12_OPTIONS1, &o1, sizeof(o1))))
        info("options1", "wave_ops=%d wave_lanes=%u-%u int64_ops=%d", o1.WaveOps, o1.WaveLaneCountMin,
             o1.WaveLaneCountMax, o1.Int64ShaderOps);
    if (SUCCEEDED(ID3D12Device_CheckFeatureSupport(dev, D3D12_FEATURE_D3D12_OPTIONS3, &o3, sizeof(o3))))
        info("options3", "casting_fully_typed=%d copy_queue_timestamps=%d", o3.CastingFullyTypedFormatSupported,
             o3.CopyQueueTimestampQueriesSupported);
    if (SUCCEEDED(ID3D12Device_CheckFeatureSupport(dev, D3D12_FEATURE_D3D12_OPTIONS4, &o4, sizeof(o4))))
        info("options4", "native_16bit_ops=%d", o4.Native16BitShaderOpsSupported);
    if (SUCCEEDED(ID3D12Device_CheckFeatureSupport(dev, D3D12_FEATURE_D3D12_OPTIONS5, &o5, sizeof(o5))))
        info("options5", "raytracing_tier=%d render_passes_tier=%d", o5.RaytracingTier, o5.RenderPassesTier);
    if (SUCCEEDED(ID3D12Device_CheckFeatureSupport(dev, D3D12_FEATURE_D3D12_OPTIONS6, &o6, sizeof(o6))))
        info("options6", "vrs_tier=%d", o6.VariableShadingRateTier);
    if (SUCCEEDED(ID3D12Device_CheckFeatureSupport(dev, D3D12_FEATURE_D3D12_OPTIONS7, &o7, sizeof(o7))))
        info("options7", "mesh_tier=%d sampler_feedback_tier=%d", o7.MeshShaderTier, o7.SamplerFeedbackTier);
    if (SUCCEEDED(ID3D12Device_CheckFeatureSupport(dev, D3D12_FEATURE_ARCHITECTURE1, &ar, sizeof(ar))))
        info("architecture", "uma=%d cache_coherent_uma=%d", ar.UMA, ar.CacheCoherentUMA);
    if (SUCCEEDED(ID3D12Device_CheckFeatureSupport(dev, D3D12_FEATURE_GPU_VIRTUAL_ADDRESS_SUPPORT, &va, sizeof(va))))
        info("va_bits", "%u per resource, %u per process", va.MaxGPUVirtualAddressBitsPerResource,
             va.MaxGPUVirtualAddressBitsPerProcess);
}

/* Typed UAV loads decide the 12_0 claim (D3D12 wants this set of formats) and BC/tiled are what streaming
 * engines read; the formats are printed with what vkd3d derives from the Vulkan format features. */
static void formats(void)
{
#define F(x) {DXGI_FORMAT_##x, #x}
    static const struct { DXGI_FORMAT f; const char *n; } list[] = {
        F(R32_FLOAT), F(R32_UINT), F(R32_SINT), F(R32G32B32A32_FLOAT), F(R32G32B32A32_UINT), F(R32G32B32A32_SINT),
        F(R16G16B16A16_FLOAT), F(R16G16B16A16_UINT), F(R16G16B16A16_SINT), F(R8G8B8A8_UNORM), F(R8G8B8A8_UINT),
        F(R8G8B8A8_SINT), F(R16_FLOAT), F(R16_UINT), F(R16_SINT), F(R8_UNORM), F(R8_UINT), F(R8_SINT),
        F(R11G11B10_FLOAT), F(R10G10B10A2_UNORM), F(BC1_UNORM), F(BC3_UNORM), F(BC5_UNORM), F(BC6H_UF16),
        F(BC7_UNORM), F(D32_FLOAT), F(D24_UNORM_S8_UINT), F(R16_TYPELESS), F(R32_TYPELESS)
    };
#undef F
    unsigned i, load_missing = 0;
    for (i = 0; i < sizeof(list) / sizeof(list[0]); i++) {
        D3D12_FEATURE_DATA_FORMAT_SUPPORT fs = {list[i].f, 0, 0};
        if (FAILED(ID3D12Device_CheckFeatureSupport(dev, D3D12_FEATURE_FORMAT_SUPPORT, &fs, sizeof(fs)))) {
            info(list[i].n, "query failed");
            continue;
        }
        info(list[i].n, "sampled=%d rt=%d uav=%d uav_load=%d uav_store=%d atomics=%d tiled=%d",
             !!(fs.Support1 & D3D12_FORMAT_SUPPORT1_SHADER_SAMPLE), !!(fs.Support1 & D3D12_FORMAT_SUPPORT1_RENDER_TARGET),
             !!(fs.Support1 & D3D12_FORMAT_SUPPORT1_TYPED_UNORDERED_ACCESS_VIEW),
             !!(fs.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_LOAD), !!(fs.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE),
             !!(fs.Support2 & D3D12_FORMAT_SUPPORT2_UAV_ATOMIC_ADD), !!(fs.Support2 & D3D12_FORMAT_SUPPORT2_TILED));
        if (i < 18 && !(fs.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_LOAD)) load_missing++;
    }
    info("typed_uav_load_set", "%u of the 18 required formats lack a typed load", load_missing);
}

static D3D12_RESOURCE_DESC tex(D3D12_RESOURCE_DIMENSION dim, DXGI_FORMAT fmt, UINT w, UINT h, UINT d, UINT mips, UINT flags)
{
    D3D12_RESOURCE_DESC r = {0};
    r.Dimension = dim; r.Width = w; r.Height = h; r.DepthOrArraySize = d; r.MipLevels = mips;
    r.Format = fmt; r.SampleDesc.Count = 1; r.Layout = D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE; /* reserved textures must use it */ r.Flags = flags;
    return r;
}

static void reserved_texture(const char *what, D3D12_RESOURCE_DESC desc)
{
    ID3D12Resource *res = NULL;
    UINT tiles = 0, subs = 1;
    D3D12_PACKED_MIP_INFO packed = {0};
    D3D12_TILE_SHAPE shape = {0};
    D3D12_SUBRESOURCE_TILING t0 = {0};
    char line[160];
    HRESULT hr = ID3D12Device_CreateReservedResource(dev, &desc, D3D12_RESOURCE_STATE_COMMON, NULL,
                                                     &IID_ID3D12Resource, (void **)&res);
    snprintf(line, sizeof line, "reserved %s created", what);
    result(SUCCEEDED(hr), line, hr);
    if (FAILED(hr)) return;
    ID3D12Device_GetResourceTiling(dev, res, &tiles, &packed, &shape, &subs, 0, &t0);
    info(what, "tiles=%u tile=%ux%ux%u packed_mips=%u subresource0_tiles=%ux%ux%u", tiles, shape.WidthInTexels,
         shape.HeightInTexels, shape.DepthInTexels, packed.NumStandardMips, t0.WidthInTiles, t0.HeightInTiles,
         t0.DepthInTiles);
    ID3D12Resource_Release(res);
}

/* A reserved buffer of 16 tiles; tiles 0..7 mapped to a heap; fill it from an upload buffer, copy it
 * back through a readback buffer, compare. */
static void reserved_buffer(void)
{
    enum { TILE = 65536, NT = 16, MAPPED = 8 };
    D3D12_RESOURCE_DESC bd = {0};
    D3D12_HEAP_PROPERTIES up = {D3D12_HEAP_TYPE_UPLOAD, 0, 0, 1, 1}, rb = {D3D12_HEAP_TYPE_READBACK, 0, 0, 1, 1};
    D3D12_HEAP_DESC hd = {0};
    D3D12_COMMAND_QUEUE_DESC qd = {D3D12_COMMAND_LIST_TYPE_DIRECT, 0, 0, 0};
    ID3D12Resource *res = NULL, *upl = NULL, *rbk = NULL;
    ID3D12Heap *heap = NULL;
    ID3D12CommandQueue *q = NULL;
    ID3D12CommandAllocator *al = NULL;
    ID3D12GraphicsCommandList *cl = NULL;
    ID3D12Fence *fence = NULL;
    HANDLE ev;
    HRESULT hr;
    D3D12_RESOURCE_BARRIER b = {0};
    D3D12_TILED_RESOURCE_COORDINATE start = {0};
    D3D12_TILE_REGION_SIZE size = {0};
    D3D12_TILE_RANGE_FLAGS rf = D3D12_TILE_RANGE_FLAG_NONE;
    UINT heap_off = 0, count = MAPPED, i, bad = 0;
    unsigned char *p;
    D3D12_RANGE none = {0, 0}, all = {0, MAPPED * TILE};

    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = (UINT64)NT * TILE; bd.Height = 1;
    bd.DepthOrArraySize = 1; bd.MipLevels = 1; bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    hr = ID3D12Device_CreateReservedResource(dev, &bd, D3D12_RESOURCE_STATE_COPY_DEST, NULL, &IID_ID3D12Resource,
                                             (void **)&res);
    result(SUCCEEDED(hr), "reserved buffer 1 MB created", hr);
    if (FAILED(hr)) return;
    info("reserved_buffer_va", "%s", ID3D12Resource_GetGPUVirtualAddress(res) ? "nonzero" : "ZERO");

    hd.SizeInBytes = (UINT64)MAPPED * TILE; hd.Properties.Type = D3D12_HEAP_TYPE_DEFAULT;
    hd.Alignment = TILE; hd.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS;
    hr = ID3D12Device_CreateHeap(dev, &hd, &IID_ID3D12Heap, (void **)&heap);
    result(SUCCEEDED(hr), "heap of 8 tiles created", hr);
    if (FAILED(hr)) return;

    hr = ID3D12Device_CreateCommandQueue(dev, &qd, &IID_ID3D12CommandQueue, (void **)&q);
    if (FAILED(hr)) { result(0, "direct queue created", hr); return; }
    size.NumTiles = MAPPED; size.UseBox = FALSE;
    ID3D12CommandQueue_UpdateTileMappings(q, res, 1, &start, &size, heap, 1, &rf, &heap_off, &count,
                                          D3D12_TILE_MAPPING_FLAG_NONE);

    bd.Width = (UINT64)MAPPED * TILE;
    up.Type = D3D12_HEAP_TYPE_UPLOAD;
    hr = ID3D12Device_CreateCommittedResource(dev, &up, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ,
                                              NULL, &IID_ID3D12Resource, (void **)&upl);
    if (SUCCEEDED(hr))
        hr = ID3D12Device_CreateCommittedResource(dev, &rb, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST,
                                                  NULL, &IID_ID3D12Resource, (void **)&rbk);
    if (FAILED(hr)) { result(0, "upload and readback buffers created", hr); return; }
    ID3D12Resource_Map(upl, 0, &none, (void **)&p);
    for (i = 0; i < MAPPED * TILE; i++) p[i] = (unsigned char)((i * 31u + (i >> 8)) & 0xff);
    ID3D12Resource_Unmap(upl, 0, NULL);

    ID3D12Device_CreateCommandAllocator(dev, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator, (void **)&al);
    ID3D12Device_CreateCommandList(dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, al, NULL, &IID_ID3D12GraphicsCommandList,
                                   (void **)&cl);
    ID3D12GraphicsCommandList_CopyBufferRegion(cl, res, 0, upl, 0, (UINT64)MAPPED * TILE);
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; b.Transition.pResource = res;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST; b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    ID3D12GraphicsCommandList_ResourceBarrier(cl, 1, &b);
    ID3D12GraphicsCommandList_CopyBufferRegion(cl, rbk, 0, res, 0, (UINT64)MAPPED * TILE);
    ID3D12GraphicsCommandList_Close(cl);
    {
        ID3D12CommandList *lists[1] = {(ID3D12CommandList *)cl};
        ID3D12CommandQueue_ExecuteCommandLists(q, 1, lists);
    }
    ID3D12Device_CreateFence(dev, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void **)&fence);
    ev = CreateEventA(NULL, FALSE, FALSE, NULL);
    ID3D12CommandQueue_Signal(q, fence, 1);
    ID3D12Fence_SetEventOnCompletion(fence, 1, ev);
    if (WaitForSingleObject(ev, 20000) != WAIT_OBJECT_0) { result(0, "copy through the mapped tiles finished", 0); return; }
    ID3D12Resource_Map(rbk, 0, &all, (void **)&p);
    for (i = 0; i < MAPPED * TILE; i++) if (p[i] != (unsigned char)((i * 31u + (i >> 8)) & 0xff)) bad++;
    ID3D12Resource_Unmap(rbk, 0, &none);
    {
        char line[96];
        snprintf(line, sizeof line, "data written to mapped tiles reads back (%u bad bytes)", bad);
        result(bad == 0, line, 0);
    }
}

int main(int argc, char **argv)
{
    static const D3D_FEATURE_LEVEL want = D3D_FEATURE_LEVEL_11_0;
    HRESULT hr;
    int i;
    for (i = 1; i < argc; i++) if (!strcmp(argv[i], "-q")) quiet = 1;

    hr = D3D12CreateDevice(NULL, want, &IID_ID3D12Device, (void **)&dev);
    result(SUCCEEDED(hr), "D3D12CreateDevice at feature level 11_0", hr);
    if (FAILED(hr)) { printf("FAILED: no device\n"); return 1; }
    caps();
    formats();

    reserved_buffer();
    reserved_texture("reserved_tex2d_rgba8_mips", tex(D3D12_RESOURCE_DIMENSION_TEXTURE2D, DXGI_FORMAT_R8G8B8A8_UNORM, 4096, 4096, 1, 0, 0));
    reserved_texture("reserved_tex2d_bc7_mips", tex(D3D12_RESOURCE_DIMENSION_TEXTURE2D, DXGI_FORMAT_BC7_UNORM, 4096, 4096, 1, 0, 0));
    reserved_texture("reserved_tex2d_bc1_array", tex(D3D12_RESOURCE_DIMENSION_TEXTURE2D, DXGI_FORMAT_BC1_UNORM, 2048, 2048, 4, 1, 0));
    reserved_texture("reserved_tex2d_r32f_uav", tex(D3D12_RESOURCE_DIMENSION_TEXTURE2D, DXGI_FORMAT_R32_FLOAT, 2048, 2048, 1, 1, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS));
    reserved_texture("reserved_tex2d_d32", tex(D3D12_RESOURCE_DIMENSION_TEXTURE2D, DXGI_FORMAT_D32_FLOAT, 2048, 2048, 1, 1, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL));
    reserved_texture("reserved_tex3d_rgba8", tex(D3D12_RESOURCE_DIMENSION_TEXTURE3D, DXGI_FORMAT_R8G8B8A8_UNORM, 256, 256, 256, 1, 0));

    if (fails) { printf("FAILED: %d check(s)\n", fails); return 1; }
    printf("OK: D3D12 checks passed\n");
    return 0;
}
