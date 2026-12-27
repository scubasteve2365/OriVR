// OriVRNative: the OpenXR side of OriVR. 32-bit, loaded into the game by the C# plugin.
//
// Threads:
//   Main thread   OriXR_BeginFrame: poll events, xrWaitFrame (paces the game), xrLocateViews.
//   Render thread render events from GL.IssuePluginEvent: create the session, then begin, copy, end each frame.
//
// Each eye image shows the game's flat rectangle seen from that eye, placed at a fixed spot in the room: the "stage".
// By default each eye image is drawn onto the stage's rectangle inside that eye's full view, with the eye pose and lens
// it was rendered from, and sent as one projection layer. The original path sends it as a quad layer visible to one
// eye only; under Virtual Desktop those quads squash and shear when the head moves. Errors are logged, never fatal: a
// failed OpenXR start leaves the game running flat.
#include <windows.h>
#include <setupapi.h>
#include <hidsdi.h>
#pragma comment(lib, "setupapi.lib")
#pragma comment(lib, "hid.lib")
#include <windows.h>
#include <d3d11_1.h>
#include <d3dcompiler.h>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <vector>
#define XR_NO_PROTOTYPES
#define XR_USE_PLATFORM_WIN32
#define XR_USE_GRAPHICS_API_D3D11
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>

#define API extern "C" __declspec(dllexport)

enum State { StateOff = 0, StateStarting = 1, StateReady = 2, StateFailed = 3 };
enum Event { EventInit = 1, EventSubmit = 2, EventShutdown = 3, EventResize = 4 };

#pragma pack(push, 4)
struct EyeView { float px, py, pz, qx, qy, qz, qw, left, right, up, down; };
struct FrameInfo {
    int running;        // session is running, so a submit must follow this call
    int shouldRender;   // the runtime wants images
    int viewsValid;     // positions and orientations are usable
    int sessionState;   // XrSessionState
    float periodMs;     // the runtime's frame period
    EyeView eye[2];
};
#pragma pack(pop)

// The eye textures travel with each frame, each holding a reference: Unity can recreate its textures at any time,
// for example when the game changes resolution, so a pointer saved earlier can go stale.
struct PendingFrame { XrTime displayTime; XrDuration period; bool shouldRender; ID3D11Texture2D* src[2]; bool viewsValid; XrPosef pose[2]; XrFovf fov[2]; };

static std::mutex g_logLock;
static std::deque<std::string> g_log;
static void Log(const char* fmt, ...) {
    char buf[512];
    va_list a;
    va_start(a, fmt);
    vsnprintf(buf, sizeof(buf), fmt, a);
    va_end(a);
    std::lock_guard<std::mutex> l(g_logLock);
    if (g_log.size() < 2000) g_log.push_back(buf);
}

static HMODULE g_loader;
static PFN_xrGetInstanceProcAddr g_gipa;
static XrInstance g_inst = XR_NULL_HANDLE;
static XrSystemId g_sys = 0;
static XrSession g_sess = XR_NULL_HANDLE;
static XrSpace g_space = XR_NULL_HANDLE;
static volatile LONG g_state = StateOff;
static volatile LONG g_running = 0;
static volatile LONG g_xrState = 0;
static ID3D11Device* g_dev;
static ID3D11DeviceContext* g_ctx;
static ID3D11Texture2D* g_src[2];
static int g_w, g_h;
static float g_stage[7] = {0, 0, -2, 2, 1.125f, 0, 1};  // centre x, y, z, width, height in metres, turn as quaternion y, w
static int g_recW, g_recH, g_newW, g_newH;
static int64_t g_format;
static PFN_xrCreateSwapchain p_createSwap;
static PFN_xrEnumerateSwapchainImages p_enumImages;
static PFN_xrDestroySwapchain p_destroySwap;
static volatile float g_sharpen = 0.0f;
static char g_dumpPath[MAX_PATH];
static volatile LONG g_dumpWanted = 0;
static ID3D11DeviceContext1* g_ctx1;
static ID3DDeviceContextState* g_passState;
static ID3D11VertexShader* g_vs;
static ID3D11PixelShader* g_ps;
static ID3D11Buffer* g_cb;
static ID3D11SamplerState* g_sampler;
static ID3D11Texture2D* g_passTex[2];
static ID3D11RenderTargetView* g_passRtv[2];
static pD3DCompile g_compile;
// In-eye stage pass: the eye image drawn onto the stage rectangle in each eye's full view (projection layer).
static volatile LONG g_layerMode = 1;  // 1 = projection layer drawn in the eyes, 0 = the original per-eye quads
static volatile LONG g_activeLayer = -1;  // what the last rendered frame really used: 1 projection, 0 quads, -1 none yet
static int g_projState;  // 0 not tried yet, 1 ready, -1 failed. Built on first use, so the panel path pays nothing for it.
static char g_runtimeName[128], g_systemName[256];
static LONG g_loggedMode = -1;
static ID3D11VertexShader* g_stageVs;
static ID3D11PixelShader* g_stagePs;
static ID3D11PixelShader* g_stagePsOver;  // the stage with a blended border, for Ambient's sparks. Made with the ambient resources
static ID3D11Buffer* g_stageCb;
static ID3D11SamplerState* g_linear;
static ID3D11RasterizerState* g_noCull;
static std::mutex g_frameLock;
static std::deque<PendingFrame> g_frames;
static unsigned long long g_submitted, g_submittedLayers, g_skippedAcquire;

struct Swap { XrSwapchain handle; std::vector<XrSwapchainImageD3D11KHR> images; };
static Swap g_swap[2];
static Swap g_proj[2];
// Surround: what the player sees around the stage. Ported from CupheadVR 1.03 (same author).
static Swap g_backdrop;                      // 16x16 image in the surround colour, a projection layer behind the panels (Green only)
static volatile LONG g_surround = 0;         // 0 black, 1 green (Virtual Desktop chroma-key passthrough), 2 transparent (runtime alpha blend)
static bool g_canAlphaBlend;                 // the runtime offers XR_ENVIRONMENT_BLEND_MODE_ALPHA_BLEND
static bool g_canAdditive;                   // the runtime offers XR_ENVIRONMENT_BLEND_MODE_ADDITIVE
static LONG g_loggedSurround = -1;
static std::vector<ID3D11RenderTargetView*> g_projRtv[2];
static int g_projW, g_projH;

static PFN_xrPollEvent p_poll;
static PFN_xrBeginSession p_beginSession;
static PFN_xrEndSession p_endSession;
static PFN_xrWaitFrame p_waitFrame;
static PFN_xrBeginFrame p_beginFrame;
static PFN_xrEndFrame p_endFrame;
static PFN_xrLocateViews p_locate;
static PFN_xrAcquireSwapchainImage p_acquire;
static PFN_xrWaitSwapchainImage p_waitImage;
static PFN_xrReleaseSwapchainImage p_release;

template <class T> static bool GetFn(const char* name, T& out) {
    PFN_xrVoidFunction f = nullptr;
    XrResult r = g_gipa(g_inst, name, &f);
    if (XR_FAILED(r) || !f) { Log("missing OpenXR function %s (%d)", name, (int)r); return false; }
    out = (T)f;
    return true;
}

static volatile LONG g_lastXrError = 0;  // the OpenXR error that stopped the start, for the menu
static volatile LONG g_noFallback = 0;   // lab test only: do not fall back to SteamVR

#define XRCHECK(call) do { XrResult r_ = (call); if (XR_FAILED(r_)) { g_lastXrError = (LONG)r_; Log("%s failed: %d", #call, (int)r_); return false; } } while (0)

static void HereDir(char* path, DWORD size) {
    HMODULE self = nullptr;
    GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)&HereDir, &self);
    GetModuleFileNameA(self, path, size);
    char* slash = strrchr(path, '\\');
    if (slash) slash[1] = 0;
}

// Contrast adaptive sharpening, after the idea of AMD FidelityFX CAS (MIT licence): each pixel is pushed away from its
// neighbours, less where local contrast is already high, so edges do not ring.
static const char* g_shader = R"(
Texture2D src : register(t0);
SamplerState pointClamp : register(s0);
cbuffer Params : register(b0) { float amount; float texelX; float texelY; float pad; };
void vs(uint id : SV_VertexID, out float4 pos : SV_Position, out float2 uv : TEXCOORD0) {
    uv = float2((id << 1) & 2, id & 2);
    pos = float4(uv.x * 2 - 1, 1 - uv.y * 2, 0, 1);
}
float4 ps(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target {
    float3 c = src.Sample(pointClamp, uv).rgb;
    float3 n = src.Sample(pointClamp, uv + float2(0, -texelY)).rgb;
    float3 s = src.Sample(pointClamp, uv + float2(0, texelY)).rgb;
    float3 e = src.Sample(pointClamp, uv + float2(texelX, 0)).rgb;
    float3 w = src.Sample(pointClamp, uv + float2(-texelX, 0)).rgb;
    float3 lo = min(c, min(n, min(s, min(e, w))));
    float3 hi = max(c, max(n, max(s, max(e, w))));
    float3 room = saturate(min(lo, 1 - hi) / max(hi, 0.0001));
    float3 weight = sqrt(room) * (-1.0 / lerp(8.0, 5.0, amount));
    float3 result = (c + (n + s + e + w) * weight) / (1 + 4 * weight);
    return float4(saturate(result), 1);
}
)";

static bool CreateSharpenPass() {
    HMODULE compilerDll = LoadLibraryA("d3dcompiler_47.dll");
    if (!compilerDll) { Log("sharpen off: no d3dcompiler_47.dll"); return false; }
    auto compile = (pD3DCompile)GetProcAddress(compilerDll, "D3DCompile");
    if (!compile) return false;
    g_compile = compile;
    ID3DBlob* vsBlob = nullptr; ID3DBlob* psBlob = nullptr; ID3DBlob* err = nullptr;
    size_t len = strlen(g_shader);
    if (FAILED(compile(g_shader, len, "sharpen", nullptr, nullptr, "vs", "vs_5_0", 0, 0, &vsBlob, &err)) ||
        FAILED(compile(g_shader, len, "sharpen", nullptr, nullptr, "ps", "ps_5_0", 0, 0, &psBlob, &err))) {
        Log("sharpen off: shader error %s", err ? (const char*)err->GetBufferPointer() : "unknown");
        return false;
    }
    g_dev->CreateVertexShader(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, &g_vs);
    g_dev->CreatePixelShader(psBlob->GetBufferPointer(), psBlob->GetBufferSize(), nullptr, &g_ps);
    D3D11_BUFFER_DESC cb{};
    cb.ByteWidth = 16;
    cb.Usage = D3D11_USAGE_DEFAULT;
    cb.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    g_dev->CreateBuffer(&cb, nullptr, &g_cb);
    D3D11_SAMPLER_DESC sd{};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    g_dev->CreateSamplerState(&sd, &g_sampler);
    // Our own pipeline state object: Unity's state is swapped out for the pass and put back untouched.
    ID3D11Device1* dev1 = nullptr;
    if (FAILED(g_dev->QueryInterface(__uuidof(ID3D11Device1), (void**)&dev1))) { Log("sharpen off: no D3D 11.1"); return false; }
    g_ctx->QueryInterface(__uuidof(ID3D11DeviceContext1), (void**)&g_ctx1);
    D3D_FEATURE_LEVEL level = g_dev->GetFeatureLevel();
    UINT stateFlags = (g_dev->GetCreationFlags() & D3D11_CREATE_DEVICE_SINGLETHREADED) ? D3D11_1_CREATE_DEVICE_CONTEXT_STATE_SINGLETHREADED : 0;
    HRESULT hr = dev1->CreateDeviceContextState(stateFlags, &level, 1, D3D11_SDK_VERSION, __uuidof(ID3D11Device), nullptr, &g_passState);
    dev1->Release();
    if (FAILED(hr) || !g_ctx1) { Log("sharpen off: no context state, %08lx", (unsigned long)hr); return false; }
    Log("sharpen pass ready");
    return g_vs && g_ps && g_cb && g_sampler;
}

static void CreatePassTargets() {
    for (int e = 0; e < 2; e++) {
        if (g_passRtv[e]) { g_passRtv[e]->Release(); g_passRtv[e] = nullptr; }
        if (g_passTex[e]) { g_passTex[e]->Release(); g_passTex[e] = nullptr; }
        D3D11_TEXTURE2D_DESC td{};
        td.Width = g_w;
        td.Height = g_h;
        td.MipLevels = td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R8G8B8A8_TYPELESS;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;  // the in-eye stage pass samples it
        if (FAILED(g_dev->CreateTexture2D(&td, nullptr, &g_passTex[e]))) continue;
        D3D11_RENDER_TARGET_VIEW_DESC rv{};
        rv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        rv.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
        g_dev->CreateRenderTargetView(g_passTex[e], &rv, &g_passRtv[e]);
    }
}

// Returns the sharpened texture, or the source when sharpening is off or cannot run.
static ID3D11Texture2D* Sharpen(int e, ID3D11Texture2D* src) {
    float amount = g_sharpen;
    if (amount <= 0.0f || !g_passState || !g_passRtv[e]) return src;
    D3D11_SHADER_RESOURCE_VIEW_DESC sv{};
    sv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    sv.Texture2D.MipLevels = 1;
    ID3D11ShaderResourceView* srv = nullptr;
    if (FAILED(g_dev->CreateShaderResourceView(src, &sv, &srv))) return src;
    ID3DDeviceContextState* unityState = nullptr;
    g_ctx1->SwapDeviceContextState(g_passState, &unityState);
    float params[4] = {amount, 1.0f / g_w, 1.0f / g_h, 0};
    g_ctx->UpdateSubresource(g_cb, 0, nullptr, params, 0, 0);
    D3D11_VIEWPORT vp{0, 0, (float)g_w, (float)g_h, 0, 1};
    g_ctx->RSSetViewports(1, &vp);
    g_ctx->OMSetRenderTargets(1, &g_passRtv[e], nullptr);
    g_ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    g_ctx->VSSetShader(g_vs, nullptr, 0);
    g_ctx->PSSetShader(g_ps, nullptr, 0);
    g_ctx->PSSetConstantBuffers(0, 1, &g_cb);
    g_ctx->PSSetSamplers(0, 1, &g_sampler);
    g_ctx->PSSetShaderResources(0, 1, &srv);
    g_ctx->Draw(3, 0);
    ID3D11ShaderResourceView* noSrv = nullptr;
    ID3D11RenderTargetView* noRtv = nullptr;
    g_ctx->PSSetShaderResources(0, 1, &noSrv);
    g_ctx->OMSetRenderTargets(1, &noRtv, nullptr);
    g_ctx1->SwapDeviceContextState(unityState, nullptr);
    if (unityState) unityState->Release();
    srv->Release();
    return g_passTex[e];
}

// Lab: writes the exact pixels going to the headset as a BMP, so the sharpen pass can be measured.
static void DumpImage(const char* tag, int e, ID3D11Texture2D* tex) {
    D3D11_TEXTURE2D_DESC td;
    tex->GetDesc(&td);
    td.Usage = D3D11_USAGE_STAGING;
    td.BindFlags = 0;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    td.MiscFlags = 0;
    ID3D11Texture2D* staging = nullptr;
    if (FAILED(g_dev->CreateTexture2D(&td, nullptr, &staging))) return;
    g_ctx->CopyResource(staging, tex);
    D3D11_MAPPED_SUBRESOURCE map;
    if (SUCCEEDED(g_ctx->Map(staging, 0, D3D11_MAP_READ, 0, &map))) {
        char path[MAX_PATH + 16];
        sprintf_s(path, "%s%s_%d.bmp", g_dumpPath, tag, e);
        FILE* f = nullptr;
        if (fopen_s(&f, path, "wb") == 0 && f) {
            BITMAPFILEHEADER fh{};
            BITMAPINFOHEADER ih{};
            fh.bfType = 0x4D42;
            fh.bfOffBits = sizeof(fh) + sizeof(ih);
            fh.bfSize = fh.bfOffBits + td.Width * td.Height * 3;
            ih.biSize = sizeof(ih);
            ih.biWidth = td.Width;
            ih.biHeight = -(LONG)td.Height;  // first row is the top of the image
            ih.biPlanes = 1;
            ih.biBitCount = 24;
            fwrite(&fh, sizeof(fh), 1, f);
            fwrite(&ih, sizeof(ih), 1, f);
            int pad = (4 - (td.Width * 3) % 4) % 4;
            std::vector<unsigned char> row(td.Width * 3 + pad);
            for (UINT y = 0; y < td.Height; y++) {
                const unsigned char* in = (const unsigned char*)map.pData + y * map.RowPitch;
                for (UINT x = 0; x < td.Width; x++) {
                    row[x * 3] = in[x * 4 + 2];
                    row[x * 3 + 1] = in[x * 4 + 1];
                    row[x * 3 + 2] = in[x * 4];
                }
                fwrite(row.data(), 1, row.size(), f);
            }
            fclose(f);
            Log("DUMP%s eye %d written, %ux%u, sharpen %.2f", tag, e, td.Width, td.Height, (float)g_sharpen);
        }
        g_ctx->Unmap(staging, 0);
    }
    staging->Release();
}

static bool CreateSwapchains() {
    for (int e = 0; e < 2; e++) {
        XrSwapchainCreateInfo c{XR_TYPE_SWAPCHAIN_CREATE_INFO};
        c.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT;
        c.format = g_format;
        c.sampleCount = 1;
        c.width = g_w;
        c.height = g_h;
        c.faceCount = c.arraySize = c.mipCount = 1;
        XRCHECK(p_createSwap(g_sess, &c, &g_swap[e].handle));
        uint32_t ic = 0;
        XRCHECK(p_enumImages(g_swap[e].handle, 0, &ic, nullptr));
        g_swap[e].images.assign(ic, XrSwapchainImageD3D11KHR{XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR});
        XRCHECK(p_enumImages(g_swap[e].handle, ic, &ic, (XrSwapchainImageBaseHeader*)g_swap[e].images.data()));
    }
    Log("swapchains %dx%d, %zu images per eye", g_w, g_h, g_swap[0].images.size());
    CreatePassTargets();
    return true;
}

// Draws the eye image as a rectangle given by four clip-space corners (top left, top right, bottom left, bottom right).
// The hardware interpolates the texture coordinates with perspective, so the picture lies flat on the stage.
static const char* g_stageShader = R"(
Texture2D src : register(t0);
Texture2D local : register(t1);   // the ambient colour history: the blurred surroundings of each point
SamplerState linearClamp : register(s0);
// os: overscan factor (the image covers os.x times the stage), background fade (in stage widths), effect strength,
// stage height / width. fx: how far effects carry (stage widths), how much brighter than their surroundings a thing
// must be to count as an effect. Used by psOverscan only.
cbuffer Stage : register(b0) { float4 corner[4]; float4 os; float4 fx; };
void vs(uint id : SV_VertexID, out float4 pos : SV_Position, out float2 uv : TEXCOORD0) {
    uv = float2(id & 1, id >> 1);
    pos = corner[id];
}
float4 ps(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target {
    return float4(src.Sample(linearClamp, uv).rgb, 1);
}
float4 psOverscan(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target {
    float3 c = src.Sample(linearClamp, uv).rgb;
    // Outside the stage (the overscan border), the scene fades out. Dark background fades within the fade reach;
    // bright things (light, sparks, effects) carry further out, so they seem to escape the screen.
    float2 q = (uv - 0.5) * os.x;
    float2 o2 = max(abs(q) - 0.5, 0) * float2(1, os.w);
    float d = length(o2);
    float fade = max(os.y, 0.001);
    float aBg = 1 - smoothstep(0, fade, d);
    if (d <= 0) return float4(c, 1);
    // Effects: what stands out from its surroundings (sparks, embers, spirit light, flashes), not what is merely bright,
    // so a bright lava cave does not spill as a whole.
    float3 around = local.SampleLevel(linearClamp, uv, 1).rgb;
    float lum = dot(c, float3(0.299, 0.587, 0.114)), lumAround = dot(around, float3(0.299, 0.587, 0.114));
    float stand = lum - lumAround * 1.1;
    float aFx = (1 - smoothstep(0, max(fx.x, 0.001), d)) * smoothstep(fx.y, fx.y + 0.25, stand) * os.z;
    return float4(c, saturate(max(aBg, aFx)));
}
)";

static bool CreateStagePass() {
    if (g_stageVs) return true;  // kept across VR off and on
    if (!g_compile || !g_passState) { Log("in-eye stage off: no shader compiler or context state, quads are used"); return false; }
    ID3DBlob* vsBlob = nullptr; ID3DBlob* psBlob = nullptr; ID3DBlob* err = nullptr;
    size_t len = strlen(g_stageShader);
    if (FAILED(g_compile(g_stageShader, len, "stage", nullptr, nullptr, "vs", "vs_5_0", 0, 0, &vsBlob, &err)) ||
        FAILED(g_compile(g_stageShader, len, "stage", nullptr, nullptr, "ps", "ps_5_0", 0, 0, &psBlob, &err))) {
        Log("in-eye stage off: shader error %s", err ? (const char*)err->GetBufferPointer() : "unknown");
        return false;
    }
    g_dev->CreateVertexShader(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, &g_stageVs);
    g_dev->CreatePixelShader(psBlob->GetBufferPointer(), psBlob->GetBufferSize(), nullptr, &g_stagePs);
    D3D11_BUFFER_DESC cb{};
    cb.ByteWidth = 96;
    cb.Usage = D3D11_USAGE_DEFAULT;
    cb.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    g_dev->CreateBuffer(&cb, nullptr, &g_stageCb);
    D3D11_SAMPLER_DESC sd{};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    g_dev->CreateSamplerState(&sd, &g_linear);
    D3D11_RASTERIZER_DESC rd{};
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_NONE;
    rd.DepthClipEnable = TRUE;
    g_dev->CreateRasterizerState(&rd, &g_noCull);
    return g_stageVs && g_stagePs && g_stageCb && g_linear && g_noCull;
}

static bool CreateProjectionSwapchains() {
    if (g_recW <= 0 || g_recH <= 0) { Log("in-eye stage off: the runtime gave no eye size, quads are used"); return false; }
    g_projW = g_recW;
    g_projH = g_recH;
    for (int e = 0; e < 2; e++) {
        XrSwapchainCreateInfo c{XR_TYPE_SWAPCHAIN_CREATE_INFO};
        c.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT;
        c.format = g_format;
        c.sampleCount = 1;
        c.width = g_projW;
        c.height = g_projH;
        c.faceCount = c.arraySize = c.mipCount = 1;
        XRCHECK(p_createSwap(g_sess, &c, &g_proj[e].handle));
        uint32_t ic = 0;
        XRCHECK(p_enumImages(g_proj[e].handle, 0, &ic, nullptr));
        g_proj[e].images.assign(ic, XrSwapchainImageD3D11KHR{XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR});
        XRCHECK(p_enumImages(g_proj[e].handle, ic, &ic, (XrSwapchainImageBaseHeader*)g_proj[e].images.data()));
        g_projRtv[e].assign(ic, nullptr);
    }
    Log("in-eye stage ready: eye views %dx%d, %zu images per eye", g_projW, g_projH, g_proj[0].images.size());
    return true;
}

struct V3 { float x, y, z; };
static V3 Rotate(const XrQuaternionf& q, V3 v) {
    // v + w t + u x t, with t = 2 (u x v) and u = (x, y, z)
    V3 t{2 * (q.y * v.z - q.z * v.y), 2 * (q.z * v.x - q.x * v.z), 2 * (q.x * v.y - q.y * v.x)};
    return {v.x + q.w * t.x + (q.y * t.z - q.z * t.y), v.y + q.w * t.y + (q.z * t.x - q.x * t.z), v.z + q.w * t.z + (q.x * t.y - q.y * t.x)};
}

// ---------------------------------------------------------------------------------------------------------------
// Ambient surround (Surround 3): an Ambilight-style glow on a wall just behind the stage.
// Once per frame, eye 0's image is shrunk to 256x144, mipmapped down, and blended into a 32x18 history of colours
// (the "LEDs"), smoothed over time like Hyperion does. Each eye then draws one big quad around the stage that reads the
// history at the nearest stage edge and fades out with distance. Everything stays in the game's gamma-space bytes.
// ---------------------------------------------------------------------------------------------------------------
static const char* g_ambShader = R"(
Texture2D src : register(t0);
Texture2D slow : register(t1);   // the same colours, followed slowly (about 1.5 s): what the eye has got used to
SamplerState linearClamp : register(s0);
// tanLRUD: the eye's lens. eyeW: eye position in stage space (stage centre at 0, x right, y up, +z toward the viewer)
// and stage width. r0H, r1, r2: rows of the eye-to-stage rotation, and stage height. p0: spread, strength, fill, behind.
// p1: history blend, 1/viewport width, 1/viewport height, overscan. p2: react (how strongly brightness changes punch).
cbuffer Amb : register(b1) { float4 tanLRUD; float4 eyeW; float4 r0H; float4 r1; float4 r2; float4 p0; float4 p1; float4 p2; };
// Flashes flare and fades dim: the light now against what it has been lately, at the same place and blur.
float gainAt(float3 now, float3 lately) {
    float a = dot(now, float3(0.299, 0.587, 0.114)), b = dot(lately, float3(0.299, 0.587, 0.114));
    return clamp(1 + p2.x * (a - b) / (b + 0.06), 0.5, 1.4);  // comfort limit: flares at most 1.4 times
}
void vsFull(uint id : SV_VertexID, out float4 pos : SV_Position, out float2 uv : TEXCOORD0) {
    uv = float2((id << 1) & 2, id & 2);
    pos = float4(uv.x * 2 - 1, 1 - uv.y * 2, 0, 1);
}
float4 psCopy(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target {
    return float4(src.Sample(linearClamp, uv).rgb, 1);
}
// 256x144 at mip 3 is 32x18: each history texel is the average of one block of the picture.
float4 psAccum(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target {
    return float4(src.SampleLevel(linearClamp, uv, 3).rgb, p1.x);
}
float hash(float2 p) { return frac(sin(dot(p, float2(12.9898, 78.233))) * 43758.5453); }
float3 saturateMore(float3 c, float s) { float l = dot(c, float3(0.299, 0.587, 0.114)); return max(lerp(l.xxx, c, s), 0); }
// Full-view pass, one per eye. Each pixel follows its line of sight into the room. Where it meets the big wall behind
// the stage, it takes the light of the nearest stage edge, spreading far beyond what real LEDs could reach. Everywhere
// (also to the sides and behind you) the room is filled with the scene's average colour, strongest toward the stage.
float4 psGlow(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target {
    float W = eyeW.w, H = r0H.w, spread = p0.x, strength = p0.y, fill = p0.z, behind = p0.w;
    float2 s = pos.xy * p1.yz;                                       // 0..1 across the eye's view, y down
    float3 dEye = float3(lerp(tanLRUD.x, tanLRUD.y, s.x), lerp(tanLRUD.z, tanLRUD.w, s.y), -1);
    float3 dir = normalize(float3(dot(r0H.xyz, dEye), dot(r1.xyz, dEye), dot(r2.xyz, dEye)));
    float3 o = eyeW.xyz;

    float3 glow = 0;
    if (dir.z < -0.0001) {
        float t = (-behind - o.z) / dir.z;
        float2 p = o.xy + dir.xy * t;                                // where the sight line meets the wall, metres
        float2 out2 = max(abs(p) - float2(W, H) * 0.5, 0);           // metres outside the stage edge
        float d = length(out2);
        float2 suv = float2(p.x / W + 0.5, 0.5 - p.y / H);
        // The image covers more than the stage; colours come from just outside the stage edge, not from the far edge
        // of the overscan border, which can show past the end of the level.
        float inner = 0.5 / max(p1.w, 1) * 1.12;
        float2 c = clamp((suv - 0.5) / max(p1.w, 1) + 0.5, max(0.5 - inner, 0.02), min(0.5 + inner, 0.98));
        // Further out, the colour comes from a blurrier copy of the history (a higher mip), so colours blend smoothly
        // into large soft clouds instead of streaks.
        float lod = log2(1 + d / max(spread * 0.15, 0.001));
        float3 col = src.SampleLevel(linearClamp, c, lod).rgb;
        col *= gainAt(col, slow.SampleLevel(linearClamp, c, lod).rgb);
        // A bright core near the edge and a long soft tail that reaches far into the room.
        float fall = 0.65 * exp(-d / max(spread * 0.35, 0.01)) + 0.35 * exp(-d / max(spread * 2.5, 0.01));
        glow = saturateMore(col, 1.4) * strength * fall;
    }
    float3 avgNow = src.SampleLevel(linearClamp, float2(0.5, 0.5), 8).rgb;
    float3 avg = saturateMore(avgNow, 1.5) * gainAt(avgNow, slow.SampleLevel(linearClamp, float2(0.5, 0.5), 8).rgb);
    float facing = saturate(dot(dir, normalize(-o)));                // 1 looking at the stage, 0 at right angles or behind
    float3 room = avg * fill * lerp(0.25, 1.0, facing * facing);
    // Flash: what got brighter in the whole picture just now, against the last second or two, lights the whole room
    // in its colour, strongest toward the stage, like a camera flash in front of you.
    float3 flash = max(avgNow - slow.SampleLevel(linearClamp, float2(0.5, 0.5), 8).rgb, 0) * p2.y;
    flash = saturateMore(flash, 1.3) * lerp(0.45, 1.0, facing);
    float peak = max(flash.r, max(flash.g, flash.b));
    flash *= min(1, 0.12 / max(peak, 0.0001));                       // comfort limit: a flash adds at most this much light
    float3 c3 = glow + room * (1 - saturate(dot(glow, 0.333))) + flash;
    c3 += (hash(pos.xy) - 0.5) / 255.0;                              // dither, so the dark gradients do not band
    return float4(saturate(c3), 1);
}
)";

static ID3D11VertexShader* g_ambVsFull;
static ID3D11PixelShader *g_ambPsCopy, *g_ambPsAccum, *g_ambPsGlow;
static ID3D11Texture2D *g_ambSmall, *g_ambHist, *g_ambSlow;
static ID3D11ShaderResourceView *g_ambSmallSrv, *g_ambHistSrv, *g_ambSlowSrv;
static ID3D11RenderTargetView *g_ambSmallRtv, *g_ambHistRtv, *g_ambSlowRtv;
static volatile float g_ambReact = 0.5f, g_ambSlowTime = 1.5f, g_ambFlash = 1.0f;
static ID3D11Buffer* g_ambCb;
static ID3D11BlendState* g_ambBlend;
static int g_ambState;                 // 0 not tried, 1 ready, -1 failed
static volatile bool g_ambPrimed, g_ambPrimed2;  // the fast and slow histories hold a real frame
static volatile float g_overscan = 1.0f, g_osFade = 0.04f, g_osEffects = 1.0f, g_osReach = 0.35f, g_osThreshold = 0.06f;  // used only with Ambient
static volatile float g_ambStrength = 1.0f, g_ambSpread = 1.0f, g_ambFill = 0.35f, g_ambBehind = 0.3f, g_ambSmooth = 0.30f;
static const int AmbSmallW = 256, AmbSmallH = 144, AmbHistW = 32, AmbHistH = 18;

// Comfort limits on the light, which fills the whole view. They hold whatever the config file says: colours take at
// least this long to follow the game, a flare is at most this much brighter than normal, and a flash adds at most this
// much light to the room (0 to 1). Gentler than the game's own flashes, but not a medical safety guarantee.
static const float AmbMinSmooth = 0.25f;

static bool CreateAmbient() {
    if (g_ambState) return g_ambState == 1;
    g_ambState = -1;
    if (!g_compile || !g_passState) { Log("ambient off: no shader compiler or context state"); return false; }
    ID3DBlob *vsB = nullptr, *pc = nullptr, *pa = nullptr, *pg = nullptr, *po = nullptr, *err = nullptr;
    size_t len = strlen(g_ambShader);
    if (FAILED(g_compile(g_ambShader, len, "ambient", nullptr, nullptr, "vsFull", "vs_5_0", 0, 0, &vsB, &err)) ||
        FAILED(g_compile(g_ambShader, len, "ambient", nullptr, nullptr, "psCopy", "ps_5_0", 0, 0, &pc, &err)) ||
        FAILED(g_compile(g_ambShader, len, "ambient", nullptr, nullptr, "psAccum", "ps_5_0", 0, 0, &pa, &err)) ||
        FAILED(g_compile(g_ambShader, len, "ambient", nullptr, nullptr, "psGlow", "ps_5_0", 0, 0, &pg, &err)) ||
        FAILED(g_compile(g_stageShader, strlen(g_stageShader), "stage", nullptr, nullptr, "psOverscan", "ps_5_0", 0, 0, &po, &err))) {
        Log("ambient off: shader error %s", err ? (const char*)err->GetBufferPointer() : "unknown");
        return false;
    }
    g_dev->CreateVertexShader(vsB->GetBufferPointer(), vsB->GetBufferSize(), nullptr, &g_ambVsFull);
    g_dev->CreatePixelShader(pc->GetBufferPointer(), pc->GetBufferSize(), nullptr, &g_ambPsCopy);
    g_dev->CreatePixelShader(pa->GetBufferPointer(), pa->GetBufferSize(), nullptr, &g_ambPsAccum);
    g_dev->CreatePixelShader(pg->GetBufferPointer(), pg->GetBufferSize(), nullptr, &g_ambPsGlow);
    g_dev->CreatePixelShader(po->GetBufferPointer(), po->GetBufferSize(), nullptr, &g_stagePsOver);
    vsB->Release(); pc->Release(); pa->Release(); pg->Release(); po->Release();

    D3D11_TEXTURE2D_DESC td{};
    td.Width = AmbSmallW; td.Height = AmbSmallH;
    td.MipLevels = 0;  // full chain, for GenerateMips
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    td.MiscFlags = D3D11_RESOURCE_MISC_GENERATE_MIPS;
    if (FAILED(g_dev->CreateTexture2D(&td, nullptr, &g_ambSmall))) { Log("ambient off: no small texture"); return false; }
    g_dev->CreateShaderResourceView(g_ambSmall, nullptr, &g_ambSmallSrv);
    D3D11_RENDER_TARGET_VIEW_DESC rv{};
    rv.Format = td.Format;
    rv.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
    g_dev->CreateRenderTargetView(g_ambSmall, &rv, &g_ambSmallRtv);

    td.Width = AmbHistW; td.Height = AmbHistH;
    td.MipLevels = 0;  // full chain: the last mip is the whole scene's average, for the room fill
    td.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;  // small changes still add up when smoothing slowly
    td.MiscFlags = D3D11_RESOURCE_MISC_GENERATE_MIPS;
    if (FAILED(g_dev->CreateTexture2D(&td, nullptr, &g_ambHist))) { Log("ambient off: no history texture"); return false; }
    g_dev->CreateShaderResourceView(g_ambHist, nullptr, &g_ambHistSrv);
    D3D11_RENDER_TARGET_VIEW_DESC hrv{};
    hrv.Format = td.Format;
    hrv.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
    g_dev->CreateRenderTargetView(g_ambHist, &hrv, &g_ambHistRtv);
    if (FAILED(g_dev->CreateTexture2D(&td, nullptr, &g_ambSlow))) { Log("ambient off: no slow history texture"); return false; }
    g_dev->CreateShaderResourceView(g_ambSlow, nullptr, &g_ambSlowSrv);
    g_dev->CreateRenderTargetView(g_ambSlow, &hrv, &g_ambSlowRtv);

    D3D11_BUFFER_DESC cb{};
    cb.ByteWidth = 128;
    cb.Usage = D3D11_USAGE_DEFAULT;
    cb.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    g_dev->CreateBuffer(&cb, nullptr, &g_ambCb);

    D3D11_BLEND_DESC bd{};
    bd.RenderTarget[0].BlendEnable = TRUE;
    bd.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
    bd.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
    bd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
    bd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
    bd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ZERO;
    bd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    g_dev->CreateBlendState(&bd, &g_ambBlend);

    bool ok = g_stagePsOver && g_ambVsFull && g_ambPsCopy && g_ambPsAccum && g_ambPsGlow && g_ambSmallSrv && g_ambSmallRtv && g_ambHistSrv && g_ambHistRtv && g_ambSlowSrv && g_ambSlowRtv && g_ambCb && g_ambBlend;
    g_ambState = ok ? 1 : -1;
    Log(ok ? "ambient ready: %dx%d colour history" : "ambient off: could not make its resources", AmbHistW, AmbHistH);
    return ok;
}

// Runs inside the private context state. Reads this frame's eye image and moves the colour history toward it.
static void UpdateAmbient(ID3D11ShaderResourceView* srcSrv, XrDuration period) {
    float dt = period > 0 ? (float)period / 1e9f : 1.0f / 90.0f;
    float blend = g_ambPrimed ? 1.0f - expf(-dt / (g_ambSmooth > AmbMinSmooth ? g_ambSmooth : AmbMinSmooth)) : 1.0f;
    g_ambPrimed = true;
    float slowBlend = g_ambPrimed2 ? 1.0f - expf(-dt / (g_ambSlowTime > 0.01f ? g_ambSlowTime : 0.01f)) : 1.0f;
    g_ambPrimed2 = true;
    float cbData[32] = {};
    cbData[24] = blend;
    g_ctx->UpdateSubresource(g_ambCb, 0, nullptr, cbData, 0, 0);
    ID3D11ShaderResourceView* noSrv = nullptr;

    // 1. Shrink the picture.
    D3D11_VIEWPORT vp{0, 0, (float)AmbSmallW, (float)AmbSmallH, 0, 1};
    g_ctx->RSSetViewports(1, &vp);
    g_ctx->RSSetState(g_noCull);
    g_ctx->OMSetBlendState(nullptr, nullptr, 0xffffffff);
    g_ctx->OMSetDepthStencilState(nullptr, 0);
    g_ctx->OMSetRenderTargets(1, &g_ambSmallRtv, nullptr);
    g_ctx->IASetInputLayout(nullptr);
    g_ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    g_ctx->VSSetShader(g_ambVsFull, nullptr, 0);
    g_ctx->PSSetShader(g_ambPsCopy, nullptr, 0);
    g_ctx->PSSetSamplers(0, 1, &g_linear);
    g_ctx->PSSetShaderResources(0, 1, &srcSrv);
    g_ctx->Draw(3, 0);
    g_ctx->PSSetShaderResources(0, 1, &noSrv);
    ID3D11RenderTargetView* noRtv = nullptr;
    g_ctx->OMSetRenderTargets(1, &noRtv, nullptr);
    g_ctx->GenerateMips(g_ambSmallSrv);

    // 2. Blend the 32x18 average into the history.
    D3D11_VIEWPORT hv{0, 0, (float)AmbHistW, (float)AmbHistH, 0, 1};
    g_ctx->RSSetViewports(1, &hv);
    g_ctx->OMSetBlendState(g_ambBlend, nullptr, 0xffffffff);
    g_ctx->OMSetRenderTargets(1, &g_ambHistRtv, nullptr);
    g_ctx->PSSetShader(g_ambPsAccum, nullptr, 0);
    g_ctx->PSSetConstantBuffers(1, 1, &g_ambCb);
    g_ctx->PSSetShaderResources(0, 1, &g_ambSmallSrv);
    g_ctx->Draw(3, 0);
    g_ctx->PSSetShaderResources(0, 1, &noSrv);
    g_ctx->OMSetRenderTargets(1, &noRtv, nullptr);
    g_ctx->GenerateMips(g_ambHistSrv);

    // 3. The same into the slow history, which follows over about a second and a half.
    cbData[24] = slowBlend;
    g_ctx->UpdateSubresource(g_ambCb, 0, nullptr, cbData, 0, 0);
    g_ctx->OMSetRenderTargets(1, &g_ambSlowRtv, nullptr);
    g_ctx->PSSetShaderResources(0, 1, &g_ambSmallSrv);
    g_ctx->Draw(3, 0);
    g_ctx->PSSetShaderResources(0, 1, &noSrv);
    g_ctx->OMSetRenderTargets(1, &noRtv, nullptr);
    g_ctx->OMSetBlendState(nullptr, nullptr, 0xffffffff);
    g_ctx->GenerateMips(g_ambSlowSrv);
}

// Runs inside the private context state, into the eye's view target, before the stage is drawn.
static void DrawAmbientGlow(ID3D11RenderTargetView* rtv, const XrPosef& pose, const XrFovf& fov) {
    // The eye in stage space: stage centre at 0, x right, y up, +z toward the viewer.
    XrQuaternionf stageInv{0, -g_stage[5], 0, g_stage[6]};
    V3 rel{pose.position.x - g_stage[0], pose.position.y - g_stage[1], pose.position.z - g_stage[2]};
    V3 o = Rotate(stageInv, rel);
    // Eye-to-stage rotation as matrix rows: columns are the eye's axes turned into stage space.
    V3 ex = Rotate(stageInv, Rotate(pose.orientation, V3{1, 0, 0}));
    V3 ey = Rotate(stageInv, Rotate(pose.orientation, V3{0, 1, 0}));
    V3 ez = Rotate(stageInv, Rotate(pose.orientation, V3{0, 0, 1}));
    float cbData[32] = {
        tanf(fov.angleLeft), tanf(fov.angleRight), tanf(fov.angleUp), tanf(fov.angleDown),
        o.x, o.y, o.z, g_stage[3],
        ex.x, ey.x, ez.x, g_stage[4],
        ex.y, ey.y, ez.y, 0,
        ex.z, ey.z, ez.z, 0,
        g_ambSpread, g_ambStrength, g_ambFill, g_ambBehind,
        0, 1.0f / g_projW, 1.0f / g_projH, g_surround == 3 ? g_overscan : 1.0f,
        g_ambReact, g_ambFlash, 0, 0};
    g_ctx->UpdateSubresource(g_ambCb, 0, nullptr, cbData, 0, 0);
    D3D11_VIEWPORT vp{0, 0, (float)g_projW, (float)g_projH, 0, 1};
    g_ctx->RSSetViewports(1, &vp);
    g_ctx->RSSetState(g_noCull);
    g_ctx->OMSetBlendState(nullptr, nullptr, 0xffffffff);
    g_ctx->OMSetDepthStencilState(nullptr, 0);
    g_ctx->OMSetRenderTargets(1, &rtv, nullptr);
    g_ctx->IASetInputLayout(nullptr);
    g_ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    g_ctx->VSSetShader(g_ambVsFull, nullptr, 0);
    g_ctx->PSSetShader(g_ambPsGlow, nullptr, 0);
    g_ctx->PSSetConstantBuffers(1, 1, &g_ambCb);
    g_ctx->PSSetSamplers(0, 1, &g_linear);
    ID3D11ShaderResourceView* both[2] = {g_ambHistSrv, g_ambSlowSrv};
    g_ctx->PSSetShaderResources(0, 2, both);
    g_ctx->Draw(3, 0);
    ID3D11ShaderResourceView* none[2] = {nullptr, nullptr};
    g_ctx->PSSetShaderResources(0, 2, none);
}

static bool SeeThrough() { return g_surround == 2 && (g_canAlphaBlend || g_canAdditive); }
static void SurroundColour(float out[4]) {
    out[0] = 0; out[1] = g_surround == 1 ? 1.0f : 0; out[2] = 0; out[3] = SeeThrough() ? 0 : 1.0f;
}

// The 16x16 backdrop, made on first use. It is cleared every frame, so a change of Surround shows at once.
static bool EnsureBackdrop() {
    if (g_backdrop.handle) return true;
    XrSwapchainCreateInfo c{XR_TYPE_SWAPCHAIN_CREATE_INFO};
    c.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT;
    c.format = g_format;
    c.sampleCount = 1;
    c.width = c.height = 16;
    c.faceCount = c.arraySize = c.mipCount = 1;
    uint32_t ic = 0;
    if (XR_SUCCEEDED(p_createSwap(g_sess, &c, &g_backdrop.handle)) && XR_SUCCEEDED(p_enumImages(g_backdrop.handle, 0, &ic, nullptr))) {
        g_backdrop.images.assign(ic, XrSwapchainImageD3D11KHR{XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR});
        p_enumImages(g_backdrop.handle, ic, &ic, (XrSwapchainImageBaseHeader*)g_backdrop.images.data());
        Log("surround backdrop ready, %u images", ic);
        return true;
    }
    Log("no surround backdrop: Green around the panels is not available");
    g_backdrop.handle = XR_NULL_HANDLE;
    return false;
}

static bool EnsureProjection() {
    if (g_projState == 0) {
        g_projState = (CreateStagePass() && CreateProjectionSwapchains()) ? 1 : -1;
        if (g_projState < 0) g_projW = 0;
    }
    return g_projState == 1;
}

// The stage's four corners in the eye's clip space: room -> eye (inverse of the located eye pose) -> the eye's lens.
// sx, sy scale the rectangle about its centre; behind moves it that many metres away from the viewer.
static void StageCornersEx(const XrPosef& eye, const XrFovf& fov, float sx, float sy, float behind, float out[16]) {
    XrQuaternionf stageTurn{0, g_stage[5], 0, g_stage[6]};
    XrQuaternionf inv{-eye.orientation.x, -eye.orientation.y, -eye.orientation.z, eye.orientation.w};
    float hw = g_stage[3] * 0.5f * sx, hh = g_stage[4] * 0.5f * sy, z = -behind;
    const V3 local[4] = {{-hw, hh, z}, {hw, hh, z}, {-hw, -hh, z}, {hw, -hh, z}};
    float l = tanf(fov.angleLeft), r = tanf(fov.angleRight), u = tanf(fov.angleUp), d = tanf(fov.angleDown);
    const float n = 0.05f, f = 100.0f;
    for (int i = 0; i < 4; i++) {
        V3 w = Rotate(stageTurn, local[i]);
        V3 rel{g_stage[0] + w.x - eye.position.x, g_stage[1] + w.y - eye.position.y, g_stage[2] + w.z - eye.position.z};
        V3 v = Rotate(inv, rel);  // eye space: x right, y up, looking down -z
        out[i * 4 + 0] = (2 * v.x + (l + r) * v.z) / (r - l);
        out[i * 4 + 1] = (2 * v.y + (u + d) * v.z) / (u - d);
        out[i * 4 + 2] = (f / (f - n)) * -v.z - f * n / (f - n);
        out[i * 4 + 3] = -v.z;
    }
}

static void StageCorners(const XrPosef& eye, const XrFovf& fov, float out[16]) { StageCornersEx(eye, fov, 1, 1, 0, out); }

// Draws the eye image onto the stage inside the eye's full view and fills one projection view. The pose and lens are
// the ones this eye image was rendered from, so the runtime's correction for late head motion matches the picture.
static bool DrawEye(int e, ID3D11Texture2D* src, const PendingFrame& f, XrCompositionLayerProjectionView& view) {
    D3D11_TEXTURE2D_DESC td;
    if (!src) { Log("eye %d has no texture this frame", e); return false; }
    src->GetDesc(&td);
    if ((int)td.Width != g_w || (int)td.Height != g_h) { Log("eye %d texture is %ux%u, expected %dx%d", e, td.Width, td.Height, g_w, g_h); return false; }
    uint32_t idx = 0;
    XrResult r = p_acquire(g_proj[e].handle, nullptr, &idx);
    if (XR_FAILED(r)) { Log("acquire failed: %d", (int)r); return false; }
    XrSwapchainImageWaitInfo wi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
    wi.timeout = 100000000;  // 100 ms
    r = p_waitImage(g_proj[e].handle, &wi);
    if (r != XR_SUCCESS) { Log("wait image: %d", (int)r); if (XR_FAILED(r)) { p_release(g_proj[e].handle, nullptr); return false; } }

    ID3D11Texture2D* image = Sharpen(e, src);
    bool srgb = g_format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    // Read and written with the same encoding, so the bytes reaching the headset are the ones the quads carried.
    ID3D11RenderTargetView*& rtv = g_projRtv[e][idx];
    if (!rtv) {
        D3D11_RENDER_TARGET_VIEW_DESC rv{};
        rv.Format = srgb ? DXGI_FORMAT_R8G8B8A8_UNORM_SRGB : DXGI_FORMAT_R8G8B8A8_UNORM;
        rv.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
        HRESULT hr = g_dev->CreateRenderTargetView(g_proj[e].images[idx].texture, &rv, &rtv);
        if (FAILED(hr)) Log("eye %d view target failed: %08lx", e, (unsigned long)hr);
    }
    D3D11_SHADER_RESOURCE_VIEW_DESC sv{};
    sv.Format = srgb ? DXGI_FORMAT_R8G8B8A8_UNORM_SRGB : DXGI_FORMAT_R8G8B8A8_UNORM;
    sv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    sv.Texture2D.MipLevels = 1;
    ID3D11ShaderResourceView* srv = nullptr;
    bool ok = rtv && SUCCEEDED(g_dev->CreateShaderResourceView(image, &sv, &srv));
    if (ok) {
        // With Ambient, the eye image may cover more than the stage (overscan); it is drawn that much bigger, blended.
        bool overscan = g_surround == 3 && g_overscan > 1.001f && CreateAmbient();
        float k = overscan ? g_overscan : 1.0f;
        float corners[24];
        StageCornersEx(f.pose[e], f.fov[e], k, k, 0, corners);
        corners[16] = k; corners[17] = g_osFade; corners[18] = g_osEffects; corners[19] = g_stage[4] / g_stage[3];
        corners[20] = g_osReach; corners[21] = g_osThreshold; corners[22] = 0; corners[23] = 0;
        ID3DDeviceContextState* unityState = nullptr;
        g_ctx1->SwapDeviceContextState(g_passState, &unityState);
        // Every piece of state is set here: the private state keeps whatever the last pass left in it.
        // The view outside the stage takes the Surround colour. The stage itself is drawn opaque with a hard edge (no
        // blending), so no pixel at its border mixes with green.
        float surround[4];
        SurroundColour(surround);
        g_ctx->ClearRenderTargetView(rtv, surround);
        // Ambient: the colour history moves on once per frame, from the left eye's image, so both eyes see the same glow.
        if (g_surround == 3 && CreateAmbient()) {
            if (e == 0) UpdateAmbient(srv, f.period);
            DrawAmbientGlow(rtv, f.pose[e], f.fov[e]);
        }
        g_ctx->UpdateSubresource(g_stageCb, 0, nullptr, corners, 0, 0);
        D3D11_VIEWPORT vp{0, 0, (float)g_projW, (float)g_projH, 0, 1};
        g_ctx->RSSetViewports(1, &vp);
        g_ctx->RSSetState(g_noCull);
        g_ctx->OMSetBlendState(overscan ? g_ambBlend : nullptr, nullptr, 0xffffffff);
        g_ctx->OMSetDepthStencilState(nullptr, 0);
        g_ctx->OMSetRenderTargets(1, &rtv, nullptr);
        g_ctx->IASetInputLayout(nullptr);
        g_ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
        g_ctx->VSSetShader(g_stageVs, nullptr, 0);
        g_ctx->VSSetConstantBuffers(0, 1, &g_stageCb);
        g_ctx->PSSetConstantBuffers(0, 1, &g_stageCb);  // the pixel shader reads the overscan settings from it too
        g_ctx->PSSetShader(overscan ? g_stagePsOver : g_stagePs, nullptr, 0);
        g_ctx->PSSetSamplers(0, 1, &g_linear);
        ID3D11ShaderResourceView* stageSrvs[2] = {srv, overscan ? g_ambHistSrv : nullptr};
        g_ctx->PSSetShaderResources(0, 2, stageSrvs);
        g_ctx->Draw(4, 0);
        ID3D11ShaderResourceView* noSrvs[2] = {nullptr, nullptr};
        ID3D11RenderTargetView* noRtv = nullptr;
        g_ctx->PSSetShaderResources(0, 2, noSrvs);
        g_ctx->OMSetRenderTargets(1, &noRtv, nullptr);
        g_ctx1->SwapDeviceContextState(unityState, nullptr);
        if (unityState) unityState->Release();
        srv->Release();
        if (g_dumpWanted) {
            DumpImage("", e, image);
            DumpImage("_view", e, g_proj[e].images[idx].texture);
            if (e == 1) g_dumpWanted = 0;
        }
    }
    p_release(g_proj[e].handle, nullptr);
    if (!ok) return false;

    view = XrCompositionLayerProjectionView{XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW};
    view.pose = f.pose[e];
    view.fov = f.fov[e];
    view.subImage.swapchain = g_proj[e].handle;
    view.subImage.imageRect.extent = {g_projW, g_projH};
    return true;
}

static void DoResize() {
    for (auto& sw : g_swap) if (sw.handle) { p_destroySwap(sw.handle); sw.handle = XR_NULL_HANDLE; }
    g_w = g_newW;
    g_h = g_newH;
    if (!CreateSwapchains()) { Log("resize failed, OpenXR stops"); g_state = StateFailed; }
}

// OpenXR add-ons (implicit API layers) load into every OpenXR program. One that only ships a 64-bit DLL cannot load
// into this 32-bit game, and the loader then fails the whole start with XR_ERROR_FILE_ACCESS_ERROR (-32). Before the
// loader starts, each implicit layer a 32-bit program would load is checked, and any whose DLL is not 32-bit is
// switched off for this process only, with the variable the layer itself declares for that.
static std::string JsonString(const std::string& text, const char* key) {
    std::string k = std::string("\"") + key + "\"";
    size_t at = text.find(k);
    if (at == std::string::npos) return "";
    at = text.find(':', at + k.size());
    if (at == std::string::npos) return "";
    at = text.find('"', at);
    if (at == std::string::npos) return "";
    std::string out;
    for (size_t i = at + 1; i < text.size(); i++) {
        char c = text[i];
        if (c == '\\' && i + 1 < text.size()) { out += text[++i]; continue; }
        if (c == '"') return out;
        out += c;
    }
    return "";
}

// 0x14c for a 32-bit DLL, 0x8664 for 64-bit, 0 when the file cannot be read.
static unsigned short DllMachine(const std::string& path) {
    FILE* f = nullptr;
    if (fopen_s(&f, path.c_str(), "rb") != 0 || !f) return 0;
    unsigned char dos[64];
    unsigned short machine = 0;
    if (fread(dos, 1, 64, f) == 64 && dos[0] == 'M' && dos[1] == 'Z') {
        long pe = *(long*)(dos + 60);
        unsigned char sig[6];
        if (fseek(f, pe, SEEK_SET) == 0 && fread(sig, 1, 6, f) == 6 && sig[0] == 'P' && sig[1] == 'E')
            machine = (unsigned short)(sig[4] | (sig[5] << 8));
    }
    fclose(f);
    return machine;
}

static std::string ReadText(const char* path) {
    std::string text;
    FILE* f = nullptr;
    if (fopen_s(&f, path, "rb") == 0 && f) {
        char buf[4096];
        size_t n;
        while ((n = fread(buf, 1, sizeof(buf), f)) > 0) text.append(buf, n);
        fclose(f);
    }
    return text;
}

// A manifest's library_path can be relative to the manifest's own folder.
static std::string FullLibraryPath(const std::string& manifest, const std::string& lib) {
    bool relative = !lib.empty() && !(lib.size() > 1 && lib[1] == ':') && lib[0] != '\\' && lib[0] != '/';
    if (!relative) return lib;
    size_t slash = manifest.find_last_of("\\/");
    return (slash == std::string::npos ? std::string() : manifest.substr(0, slash + 1)) + lib;
}

// The runtime the loader will use: the variable first, then the 32-bit view of HKLM, which is what a 32-bit program reads.
static std::string ActiveRuntimeManifest() {
    char value[1024];
    DWORD n = GetEnvironmentVariableA("XR_RUNTIME_JSON", value, sizeof(value));
    if (n > 0 && n < sizeof(value)) return value;
    DWORD size = sizeof(value);
    if (RegGetValueA(HKEY_LOCAL_MACHINE, "SOFTWARE\\Khronos\\OpenXR\\1", "ActiveRuntime", RRF_RT_REG_SZ, nullptr, value, &size) == ERROR_SUCCESS) return value;
    return "";
}

// Empty when the manifest looks loadable by this 32-bit game, otherwise what is wrong with it.
static std::string RuntimeProblem(const std::string& manifest) {
    if (manifest.empty()) return "no 32-bit runtime is set";
    std::string text = ReadText(manifest.c_str());
    if (text.empty()) return "its manifest file is missing or empty";
    std::string lib = JsonString(text, "library_path");
    if (lib.empty()) return "its manifest names no DLL";
    unsigned short machine = DllMachine(FullLibraryPath(manifest, lib));
    if (machine == 0) return "its DLL is missing or unreadable";
    if (machine != 0x14c) return "its DLL is not 32-bit";
    return "";
}

// SteamVR's 32-bit runtime, wherever SteamVR is installed. Empty if there is none that looks usable.
static std::string FindSteamVr32() {
    const char* file = "\\steamxr_win32.json";
    char base[MAX_PATH];
    DWORD n = GetEnvironmentVariableA("LOCALAPPDATA", base, sizeof(base));
    if (n > 0 && n < sizeof(base)) {
        std::string root = JsonString(ReadText((std::string(base) + "\\openvr\\openvrpaths.vrpath").c_str()), "runtime");
        if (!root.empty() && RuntimeProblem(root + file).empty()) return root + file;
    }
    DWORD size = sizeof(base);
    if (RegGetValueA(HKEY_CURRENT_USER, "Software\\Valve\\Steam", "SteamPath", RRF_RT_REG_SZ, nullptr, base, &size) == ERROR_SUCCESS) {
        std::string path = std::string(base) + "\\steamapps\\common\\SteamVR" + file;
        for (auto& c : path) if (c == '/') c = '\\';
        if (RuntimeProblem(path).empty()) return path;
    }
    return "";
}

// Add-ons kept for this game, in case OpenXR fails with -32 and they have to be switched off after all.
static std::vector<std::string> g_keptOffSwitches;  // their disable_environment variables
static std::string g_keptNames;                     // names with an off switch
static std::string g_stuckNames;                    // names without one
static char g_failedLayers[512];                    // for the menu when VR did not start

static void CheckLayers(HKEY root, const char* rootName) {
    HKEY key;
    if (RegOpenKeyExA(root, "SOFTWARE\\Khronos\\OpenXR\\1\\ApiLayers\\Implicit", 0, KEY_READ, &key) != ERROR_SUCCESS) return;
    for (DWORD i = 0;; i++) {
        char manifest[1024];
        DWORD nameLen = sizeof(manifest), type = 0, data = 0, dataLen = sizeof(data);
        LONG r = RegEnumValueA(key, i, manifest, &nameLen, nullptr, &type, (BYTE*)&data, &dataLen);
        if (r == ERROR_NO_MORE_ITEMS) break;
        if (r != ERROR_SUCCESS) continue;
        if (type == REG_DWORD && data != 0) { Log("OpenXR layer %s (%s): switched off in Windows, skipped", manifest, rootName); continue; }
        std::string text = ReadText(manifest);
        std::string name = JsonString(text, "name");
        std::string lib = JsonString(text, "library_path");
        std::string off = JsonString(text, "disable_environment");
        std::string full = FullLibraryPath(manifest, lib);
        unsigned short machine = full.empty() ? 0 : DllMachine(full);
        const char* kind = machine == 0x14c ? "32-bit" : machine == 0x8664 ? "64-bit" : machine == 0 ? "unreadable" : "other";
        if (machine == 0x14c) {
            Log("OpenXR layer %s (%s): 32-bit, kept. %s", name.c_str(), rootName, full.c_str());
            if (!off.empty()) {
                g_keptOffSwitches.push_back(off);
                g_keptNames += (g_keptNames.empty() ? "" : ", ") + name;
            } else {
                g_stuckNames += (g_stuckNames.empty() ? "" : ", ") + name;
            }
        } else if (!off.empty()) {
            SetEnvironmentVariableA(off.c_str(), "1");
            Log("OpenXR layer %s (%s): DLL is %s, switched off for this game (%s=1). %s", name.c_str(), rootName, kind, off.c_str(), full.c_str());
        } else {
            Log("OpenXR layer %s (%s): DLL is %s and the layer has no off switch, OpenXR may fail. %s", name.c_str(), rootName, kind, full.c_str());
        }
    }
    RegCloseKey(key);
}

static bool StartXr() {
    char path[MAX_PATH];
    HereDir(path, MAX_PATH);
    strcat_s(path, "openxr_loader.dll");
    g_lastXrError = 0;
    // A 32-bit program reads the 32-bit view of HKLM. HKCU\Software is shared by both.
    g_keptOffSwitches.clear();
    g_keptNames.clear();
    g_stuckNames.clear();
    g_failedLayers[0] = 0;
    CheckLayers(HKEY_LOCAL_MACHINE, "HKLM");
    CheckLayers(HKEY_CURRENT_USER, "HKCU");
    std::string active = ActiveRuntimeManifest();
    std::string activeProblem = RuntimeProblem(active);
    Log("OpenXR 32-bit runtime: %s (%s)", active.empty() ? "none" : active.c_str(), activeProblem.empty() ? "looks usable" : activeProblem.c_str());
    g_loader = LoadLibraryA(path);
    if (!g_loader) { Log("could not load %s, error %lu", path, GetLastError()); return false; }
    g_gipa = (PFN_xrGetInstanceProcAddr)GetProcAddress(g_loader, "xrGetInstanceProcAddr");
    if (!g_gipa) { Log("loader has no xrGetInstanceProcAddr"); return false; }

    // Everything the runtime offers, for reports from headsets the lab does not have.
    PFN_xrEnumerateInstanceExtensionProperties enumExt = nullptr;
    if (XR_SUCCEEDED(g_gipa(XR_NULL_HANDLE, "xrEnumerateInstanceExtensionProperties", (PFN_xrVoidFunction*)&enumExt)) && enumExt) {
        uint32_t n = 0;
        if (XR_SUCCEEDED(enumExt(nullptr, 0, &n, nullptr)) && n) {
            std::vector<XrExtensionProperties> props(n, XrExtensionProperties{XR_TYPE_EXTENSION_PROPERTIES});
            if (XR_SUCCEEDED(enumExt(nullptr, n, &n, props.data()))) {
                std::string line;
                for (uint32_t i = 0; i < n; i++) {
                    if (line.size() + strlen(props[i].extensionName) > 400) { Log("extensions: %s", line.c_str()); line.clear(); }
                    line += props[i].extensionName;
                    line += ' ';
                }
                if (!line.empty()) Log("extensions: %s", line.c_str());
                Log("extensions offered: %u", n);
            }
        }
    }

    PFN_xrCreateInstance createInstance;
    if (!GetFn("xrCreateInstance", createInstance)) return false;
    const char* exts[] = {XR_KHR_D3D11_ENABLE_EXTENSION_NAME};
    XrInstanceCreateInfo ici{XR_TYPE_INSTANCE_CREATE_INFO};
    strcpy_s(ici.applicationInfo.applicationName, "OriVR");
    ici.applicationInfo.applicationVersion = 1;
    strcpy_s(ici.applicationInfo.engineName, "Unity 5.3");
    ici.applicationInfo.apiVersion = XR_MAKE_VERSION(1, 0, 0);
    ici.enabledExtensionCount = 1;
    ici.enabledExtensionNames = exts;
    XrResult created = createInstance(&ici, &g_inst);
    if (created == XR_ERROR_RUNTIME_UNAVAILABLE) {
        // A 32-bit game has its own OpenXR runtime setting, separate from 64-bit games, and it can be empty or stale on a
        // PC where other VR games work. SteamVR ships a 32-bit runtime, so use that for this game only. Nothing in Windows
        // is changed. A runtime that starts normally is never overridden.
        std::string steam = g_noFallback ? std::string() : FindSteamVr32();
        if (steam.empty()) {
            Log("OpenXR runtime unavailable, and no 32-bit SteamVR runtime was found to use instead");
        } else if (_stricmp(steam.c_str(), active.c_str()) == 0) {
            Log("OpenXR runtime unavailable, and it is already SteamVR's: %s", steam.c_str());
        } else {
            Log("OpenXR runtime unavailable, using SteamVR for this game only: %s", steam.c_str());
            SetEnvironmentVariableA("XR_RUNTIME_JSON", steam.c_str());
            created = createInstance(&ici, &g_inst);
        }
    }
    if (created == XR_ERROR_FILE_ACCESS_ERROR) {
        // -32: the loader could not load an add-on (API layer). A 32-bit add-on can still refuse to load into this game
        // (ReShade's did for a player, 2026-11-10). Try again with every add-on that has an off switch switched off, for
        // this game only. Nothing in Windows changes and the add-ons keep working in other programs.
        if (!g_keptOffSwitches.empty()) {
            Log("OpenXR could not load an add-on (-32). Trying again with these add-ons switched off for this game only: %s", g_keptNames.c_str());
            for (auto& v : g_keptOffSwitches) SetEnvironmentVariableA(v.c_str(), "1");
            created = createInstance(&ici, &g_inst);
            if (XR_SUCCEEDED(created)) Log("OpenXR started with those add-ons switched off");
            else Log("still failing with those add-ons switched off: %d", (int)created);
        }
        if (XR_FAILED(created)) {
            std::string names = g_keptNames + (g_keptNames.empty() || g_stuckNames.empty() ? "" : ", ") + g_stuckNames;
            strncpy_s(g_failedLayers, names.c_str(), _TRUNCATE);
            if (!g_stuckNames.empty()) Log("add-ons without an off switch, which the mod cannot skip: %s", g_stuckNames.c_str());
        }
    }
    XRCHECK(created);

    PFN_xrGetInstanceProperties props;
    if (GetFn("xrGetInstanceProperties", props)) {
        XrInstanceProperties ip{XR_TYPE_INSTANCE_PROPERTIES};
        if (XR_SUCCEEDED(props(g_inst, &ip))) {
            Log("runtime %s %u.%u.%u", ip.runtimeName, XR_VERSION_MAJOR(ip.runtimeVersion), XR_VERSION_MINOR(ip.runtimeVersion), XR_VERSION_PATCH(ip.runtimeVersion));
            strcpy_s(g_runtimeName, ip.runtimeName);
        }
    }

    PFN_xrGetSystem getSystem;
    if (!GetFn("xrGetSystem", getSystem)) return false;
    XrSystemGetInfo sgi{XR_TYPE_SYSTEM_GET_INFO};
    sgi.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
    XRCHECK(getSystem(g_inst, &sgi, &g_sys));

    g_canAlphaBlend = g_canAdditive = false;
    PFN_xrEnumerateEnvironmentBlendModes enumBlend;
    if (GetFn("xrEnumerateEnvironmentBlendModes", enumBlend)) {
        XrEnvironmentBlendMode modes[8];
        uint32_t n = 0;
        if (XR_SUCCEEDED(enumBlend(g_inst, g_sys, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 8, &n, modes))) {
            std::string list;
            for (uint32_t i = 0; i < n; i++) {
                list += modes[i] == XR_ENVIRONMENT_BLEND_MODE_OPAQUE ? "opaque " : modes[i] == XR_ENVIRONMENT_BLEND_MODE_ADDITIVE ? "additive " :
                        modes[i] == XR_ENVIRONMENT_BLEND_MODE_ALPHA_BLEND ? "alpha_blend " : "other ";
                if (modes[i] == XR_ENVIRONMENT_BLEND_MODE_ALPHA_BLEND) g_canAlphaBlend = true;
                if (modes[i] == XR_ENVIRONMENT_BLEND_MODE_ADDITIVE) g_canAdditive = true;
            }
            Log("see-through modes: %s(Transparent surround %s)", list.c_str(),
                g_canAlphaBlend ? "uses alpha blend" : g_canAdditive ? "uses additive" : "not offered, black used");
        }
    }

    PFN_xrGetSystemProperties sysProps;
    if (GetFn("xrGetSystemProperties", sysProps)) {
        XrSystemProperties sp{XR_TYPE_SYSTEM_PROPERTIES};
        if (XR_SUCCEEDED(sysProps(g_inst, g_sys, &sp))) {
            Log("headset %s, vendor %u", sp.systemName, sp.vendorId);
            strcpy_s(g_systemName, sp.systemName);
        }
    }

    PFN_xrGetD3D11GraphicsRequirementsKHR req11;
    if (!GetFn("xrGetD3D11GraphicsRequirementsKHR", req11)) return false;
    XrGraphicsRequirementsD3D11KHR req{XR_TYPE_GRAPHICS_REQUIREMENTS_D3D11_KHR};
    XRCHECK(req11(g_inst, g_sys, &req));
    IDXGIDevice* dxgi = nullptr;
    IDXGIAdapter* adapter = nullptr;
    if (SUCCEEDED(g_dev->QueryInterface(__uuidof(IDXGIDevice), (void**)&dxgi)) && SUCCEEDED(dxgi->GetAdapter(&adapter))) {
        DXGI_ADAPTER_DESC d;
        adapter->GetDesc(&d);
        Log("game adapter %ls LUID %08lx:%08lx, runtime wants %08lx:%08lx", d.Description, (unsigned long)d.AdapterLuid.HighPart, d.AdapterLuid.LowPart,
            (unsigned long)req.adapterLuid.HighPart, req.adapterLuid.LowPart);
        bool zero = req.adapterLuid.HighPart == 0 && req.adapterLuid.LowPart == 0;  // SteamVR's null driver reports zero
        if (!zero && (d.AdapterLuid.HighPart != req.adapterLuid.HighPart || d.AdapterLuid.LowPart != req.adapterLuid.LowPart))
            Log("WARNING: the headset's GPU is not the one the game runs on");
        adapter->Release();
    }
    if (dxgi) dxgi->Release();

    PFN_xrCreateSession createSession;
    if (!GetFn("xrCreateSession", createSession)) return false;
    XrGraphicsBindingD3D11KHR bind{XR_TYPE_GRAPHICS_BINDING_D3D11_KHR};
    bind.device = g_dev;
    XrSessionCreateInfo sci{XR_TYPE_SESSION_CREATE_INFO};
    sci.next = &bind;
    sci.systemId = g_sys;
    XRCHECK(createSession(g_inst, &sci, &g_sess));

    PFN_xrCreateReferenceSpace createSpace;
    if (!GetFn("xrCreateReferenceSpace", createSpace)) return false;
    XrReferenceSpaceCreateInfo rsci{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
    rsci.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
    rsci.poseInReferenceSpace.orientation.w = 1.0f;
    XRCHECK(createSpace(g_sess, &rsci, &g_space));

    D3D11_TEXTURE2D_DESC td;
    g_src[0]->GetDesc(&td);
    Log("eye texture %ux%u format %d", td.Width, td.Height, (int)td.Format);

    PFN_xrEnumerateSwapchainFormats enumFormats;
    if (!GetFn("xrEnumerateSwapchainFormats", enumFormats)) return false;
    uint32_t n = 0;
    XRCHECK(enumFormats(g_sess, 0, &n, nullptr));
    std::vector<int64_t> formats(n);
    XRCHECK(enumFormats(g_sess, n, &n, formats.data()));
    // The game draws in gamma space. Copying those bytes into an sRGB-labelled image makes the compositor decode them
    // correctly. The two formats share one typeless family, so the copy is a plain byte copy.
    int64_t format = 0;
    for (auto f : formats) if (f == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB) format = f;
    if (!format) for (auto f : formats) if (f == DXGI_FORMAT_R8G8B8A8_UNORM) format = f;
    if (!format) { Log("the runtime offers no RGBA8 swapchain format"); return false; }
    Log("swapchain format %d", (int)format);

    g_format = format;
    if (!GetFn("xrCreateSwapchain", p_createSwap) || !GetFn("xrEnumerateSwapchainImages", p_enumImages) || !GetFn("xrDestroySwapchain", p_destroySwap)) return false;

    PFN_xrEnumerateViewConfigurationViews enumViews;
    if (GetFn("xrEnumerateViewConfigurationViews", enumViews)) {
        XrViewConfigurationView v[2] = {XrViewConfigurationView{XR_TYPE_VIEW_CONFIGURATION_VIEW}, XrViewConfigurationView{XR_TYPE_VIEW_CONFIGURATION_VIEW}};
        uint32_t vc = 0;
        if (XR_SUCCEEDED(enumViews(g_inst, g_sys, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 2, &vc, v))) {
            g_recW = (int)v[0].recommendedImageRectWidth;
            g_recH = (int)v[0].recommendedImageRectHeight;
            Log("headset recommends %dx%d per eye", g_recW, g_recH);
        }
    }
    CreateSharpenPass();
    if (!CreateSwapchains()) return false;

    return GetFn("xrPollEvent", p_poll) && GetFn("xrBeginSession", p_beginSession) && GetFn("xrEndSession", p_endSession) &&
           GetFn("xrWaitFrame", p_waitFrame) && GetFn("xrBeginFrame", p_beginFrame) && GetFn("xrEndFrame", p_endFrame) &&
           GetFn("xrLocateViews", p_locate) && GetFn("xrAcquireSwapchainImage", p_acquire) &&
           GetFn("xrWaitSwapchainImage", p_waitImage) && GetFn("xrReleaseSwapchainImage", p_release);
}

static void DoInit() {
    if (!g_src[0] || !g_src[1]) { Log("no eye textures set"); g_state = StateFailed; return; }
    g_src[0]->GetDevice(&g_dev);
    g_dev->GetImmediateContext(&g_ctx);
    bool ok = StartXr();
    g_state = ok ? StateReady : StateFailed;
    Log(ok ? "OpenXR ready" : "OpenXR start failed, the game stays flat");
}

static void ReleaseFrame(PendingFrame& f) {
    for (auto& t : f.src) { if (t) t->Release(); t = nullptr; }
}

static bool CopyEye(int e, ID3D11Texture2D* src, XrCompositionLayerQuad& quad) {
    D3D11_TEXTURE2D_DESC td;
    if (!src) { Log("eye %d has no texture this frame", e); return false; }
    src->GetDesc(&td);
    if ((int)td.Width != g_w || (int)td.Height != g_h) { Log("eye %d texture is %ux%u, expected %dx%d", e, td.Width, td.Height, g_w, g_h); return false; }
    uint32_t idx = 0;
    XrResult r = p_acquire(g_swap[e].handle, nullptr, &idx);
    if (XR_FAILED(r)) { Log("acquire failed: %d", (int)r); return false; }
    XrSwapchainImageWaitInfo wi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
    wi.timeout = 100000000;  // 100 ms
    r = p_waitImage(g_swap[e].handle, &wi);
    if (r != XR_SUCCESS) { Log("wait image: %d", (int)r); if (XR_FAILED(r)) return false; }
    ID3D11Texture2D* finalImage = Sharpen(e, src);
    g_ctx->CopySubresourceRegion(g_swap[e].images[idx].texture, 0, 0, 0, 0, finalImage, 0, nullptr);
    if (g_dumpWanted) {
        DumpImage("", e, finalImage);
        if (e == 1) g_dumpWanted = 0;
    }
    p_release(g_swap[e].handle, nullptr);

    quad = XrCompositionLayerQuad{XR_TYPE_COMPOSITION_LAYER_QUAD};
    quad.space = g_space;
    quad.eyeVisibility = e == 0 ? XR_EYE_VISIBILITY_LEFT : XR_EYE_VISIBILITY_RIGHT;
    quad.subImage.swapchain = g_swap[e].handle;
    quad.subImage.imageRect.extent = {g_w, g_h};
    quad.pose.orientation.y = g_stage[5];
    quad.pose.orientation.w = g_stage[6];
    quad.pose.position = {g_stage[0], g_stage[1], g_stage[2]};
    quad.size = {g_stage[3], g_stage[4]};
    return true;
}

static void DoSubmit() {
    PendingFrame f;
    {
        std::lock_guard<std::mutex> l(g_frameLock);
        if (g_frames.empty()) return;
        f = g_frames.front();
        g_frames.pop_front();
    }
    XrResult r = p_beginFrame(g_sess, nullptr);
    if (XR_FAILED(r)) { Log("xrBeginFrame failed: %d", (int)r); ReleaseFrame(f); return; }
    XrCompositionLayerQuad quads[2];
    XrCompositionLayerProjectionView views[2];
    XrCompositionLayerProjection proj{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
    const XrCompositionLayerBaseHeader* layers[3];
    XrCompositionLayerProjection backdrop{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
    XrCompositionLayerProjectionView bviews[2] = {{XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW}, {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW}};
    uint32_t count = 0;
    // Ambient is drawn into the eyes' views, so it always uses the in-eye (Steady) path.
    LONG mode = ((g_layerMode || g_surround == 3) && f.viewsValid && EnsureProjection()) ? 1 : 0;
    if (f.shouldRender) g_activeLayer = mode;
    if (f.shouldRender && mode != g_loggedMode) {
        g_loggedMode = mode;
        if (mode) Log("LAYER projection: stage drawn in the eyes, %dx%d per eye", g_projW, g_projH);
        else Log("LAYER quads: stage as one floating panel per eye (%s)", !g_layerMode ? "chosen" : g_projState < 0 ? "in-eye pass unavailable" : "no head tracking");
    }
    if (f.shouldRender && mode) {
        if (DrawEye(0, f.src[0], f, views[0]) && DrawEye(1, f.src[1], f, views[1])) {
            proj.space = g_space;
            proj.viewCount = 2;
            proj.views = views;
            if (SeeThrough()) proj.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
            layers[0] = (XrCompositionLayerBaseHeader*)&proj;
            count = 1;
        } else {
            g_skippedAcquire++;
        }
    } else if (f.shouldRender) {
        // Black keeps the original behaviour (nothing behind the panels). Green puts a green projection layer behind them.
        bool haveBackdrop = false;
        if (g_surround == 1 && f.viewsValid && EnsureBackdrop()) {
            uint32_t idx = 0;
            if (XR_SUCCEEDED(p_acquire(g_backdrop.handle, nullptr, &idx))) {
                XrSwapchainImageWaitInfo wi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
                wi.timeout = 100000000;
                p_waitImage(g_backdrop.handle, &wi);
                D3D11_RENDER_TARGET_VIEW_DESC rv{};
                rv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
                rv.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
                ID3D11RenderTargetView* brtv = nullptr;
                if (SUCCEEDED(g_dev->CreateRenderTargetView(g_backdrop.images[idx].texture, &rv, &brtv))) {
                    float colour[4];
                    SurroundColour(colour);
                    g_ctx->ClearRenderTargetView(brtv, colour);
                    brtv->Release();
                }
                p_release(g_backdrop.handle, nullptr);
                for (int e = 0; e < 2; e++) {
                    bviews[e].pose = f.pose[e];
                    bviews[e].fov = f.fov[e];
                    bviews[e].subImage.swapchain = g_backdrop.handle;
                    bviews[e].subImage.imageRect.extent = {16, 16};
                }
                backdrop.space = g_space;
                backdrop.viewCount = 2;
                backdrop.views = bviews;
                haveBackdrop = true;
            }
        }
        if (CopyEye(0, f.src[0], quads[0]) && CopyEye(1, f.src[1], quads[1])) {
            if (haveBackdrop) layers[count++] = (XrCompositionLayerBaseHeader*)&backdrop;
            layers[count++] = (XrCompositionLayerBaseHeader*)&quads[0];
            layers[count++] = (XrCompositionLayerBaseHeader*)&quads[1];
        } else {
            g_skippedAcquire++;
        }
    }
    XrFrameEndInfo fei{XR_TYPE_FRAME_END_INFO};
    fei.displayTime = f.displayTime;
    fei.environmentBlendMode = !SeeThrough() ? XR_ENVIRONMENT_BLEND_MODE_OPAQUE
        : g_canAlphaBlend ? XR_ENVIRONMENT_BLEND_MODE_ALPHA_BLEND : XR_ENVIRONMENT_BLEND_MODE_ADDITIVE;
    if (f.shouldRender && g_surround != g_loggedSurround) {
        g_loggedSurround = g_surround;
        Log("SURROUND %s%s", g_surround == 1 ? "green" : g_surround == 2 ? "transparent" : g_surround == 3 ? "ambient" : "black",
            g_surround == 2 && !SeeThrough() ? " asked, but the runtime offers no see-through blend mode: black used"
            : !SeeThrough() ? "" : g_canAlphaBlend ? " (alpha blend)" : " (additive)");
    }
    fei.layerCount = count;
    fei.layers = layers;
    r = p_endFrame(g_sess, &fei);
    ReleaseFrame(f);
    if (XR_FAILED(r)) { Log("xrEndFrame failed: %d", (int)r); return; }
    g_submitted++;
    if (count) g_submittedLayers++;
}

static void DoShutdown() {
    Log("shutting down, frames %llu, with images %llu, skipped %llu", g_submitted, g_submittedLayers, g_skippedAcquire);
    if (g_inst) {
        PFN_xrDestroyInstance destroy;
        if (GetFn("xrDestroyInstance", destroy)) destroy(g_inst);  // takes the session, spaces and swapchains with it
    }
    for (auto& sw : g_swap) sw.handle = XR_NULL_HANDLE;
    for (int e = 0; e < 2; e++) {
        for (auto& v : g_projRtv[e]) if (v) v->Release();
        g_projRtv[e].clear();
        g_proj[e].handle = XR_NULL_HANDLE;
        g_proj[e].images.clear();
    }
    g_projW = 0;
    g_projState = 0;
    g_backdrop.handle = XR_NULL_HANDLE;
    g_backdrop.images.clear();
    g_loggedSurround = -1;
    g_activeLayer = -1;
    g_loggedMode = -1;
    g_inst = XR_NULL_HANDLE;
    g_sess = XR_NULL_HANDLE;
    g_space = XR_NULL_HANDLE;
    g_running = 0;
    g_state = StateOff;
    std::lock_guard<std::mutex> l(g_frameLock);
    for (auto& f : g_frames) ReleaseFrame(f);
    g_frames.clear();
}

static void __stdcall RenderEvent(int id) {
    if (id == EventInit && g_state == StateStarting) DoInit();
    else if (id == EventSubmit && g_state == StateReady) DoSubmit();
    else if (id == EventResize && g_state == StateReady) DoResize();
    else if (id == EventShutdown && g_state != StateOff) DoShutdown();
}

API void* OriXR_GetRenderEvent() { return (void*)RenderEvent; }
API int OriXR_State() { return (int)g_state; }

API void OriXR_SetStage(float cx, float cy, float cz, float width, float height, float qy, float qw) {
    g_stage[0] = cx; g_stage[1] = cy; g_stage[2] = cz; g_stage[3] = width; g_stage[4] = height; g_stage[5] = qy; g_stage[6] = qw;
}

// Takes effect with the next resize event on the render thread.
API void OriXR_SetSize(int width, int height) { g_newW = width; g_newH = height; }
API void OriXR_SetSharpen(float amount) { g_sharpen = amount; }
API void OriXR_DumpNext(const char* basePath) { strcpy_s(g_dumpPath, basePath); g_dumpWanted = 1; }
API int OriXR_RecommendedWidth() { return g_recW; }
API void OriXR_SetLayerMode(int mode) { g_layerMode = mode ? 1 : 0; }
// ---------------------------------------------------------------------------------------------------------------------
// PlayStation pads for the mod menu. The game only knows Xbox (XInput) pads and a generic joystick mapping, so a
// DualSense or DualShock 4 is read here directly through Windows' HID functions, on its own thread, read-only. The game
// itself is not changed: players still play through Steam Input or the game's own joystick mapping.
// Report layouts: report ID first, then left stick X, Y, right stick X, Y, then the button bytes:
//   byte 0: low 4 bits d-pad (0 up, clockwise to 7 up-left, 8 none), 0x10 Square, 0x20 Cross, 0x40 Circle, 0x80 Triangle
//   byte 1: 0x01 L1, 0x02 R1, 0x04 L2, 0x08 R2, 0x10 Create/Share, 0x20 Options, 0x40 L3, 0x80 R3
//   byte 2: 0x01 PS
// DualSense USB report 0x01 (64 bytes) has triggers and a counter before the buttons; Bluetooth report 0x31 adds one
// byte in front; the short Bluetooth report 0x01 is laid out like a DualShock 4 (10 bytes, but Windows can hand it over
// padded to the pad's longest report, 78 bytes, so only exactly 64 bytes is the USB layout). DualShock 4 Bluetooth report 0x11 adds two.
static volatile LONG g_padButtons;           // PadBit flags, 0 when no pad
static volatile LONG g_padStick = (LONG)0x80808080;  // left x | left y << 8 | right x << 16 | right y << 24, 128 centre, y grows downward
static volatile LONG g_padKind;              // 0 none, 1 DualShock 4, 2 DualSense
static volatile LONG g_padStarted;
static double g_padStartSeconds;
enum PadBit { PadUp = 1, PadDown = 2, PadLeft = 4, PadRight = 8, PadCross = 16, PadCircle = 32, PadSquare = 64, PadTriangle = 128,
              PadL3 = 256, PadR3 = 512, PadOptions = 1024, PadCreate = 2048, PadPS = 4096,
              PadL1 = 8192, PadR1 = 16384, PadL2 = 32768, PadR2 = 65536, PadConnected = 1 << 30 };

static bool ParsePadReport(int kind, const unsigned char* r, DWORD n, LONG& buttons, LONG& stick) {
    int lx, b;
    if (n < 10) return false;
    if (kind == 2 && r[0] == 0x01 && n == 64) { lx = 1; b = 8; }        // DualSense, USB
    else if (kind == 2 && r[0] == 0x31 && n >= 13) { lx = 2; b = 9; }   // DualSense, Bluetooth full report
    else if (r[0] == 0x01) { lx = 1; b = 5; }                            // DualShock 4 USB, either pad's short Bluetooth report
    else if (kind == 1 && r[0] == 0x11 && n >= 12) { lx = 3; b = 7; }   // DualShock 4, Bluetooth full report
    else return false;
    unsigned b0 = r[b], b1 = r[b + 1], b2 = r[b + 2];
    static const LONG hat[9] = {PadUp, PadUp | PadRight, PadRight, PadDown | PadRight, PadDown, PadDown | PadLeft, PadLeft, PadUp | PadLeft, 0};
    LONG v = PadConnected | hat[(b0 & 0x0f) > 8 ? 8 : (b0 & 0x0f)];
    if (b0 & 0x10) v |= PadSquare;
    if (b0 & 0x20) v |= PadCross;
    if (b0 & 0x40) v |= PadCircle;
    if (b0 & 0x80) v |= PadTriangle;
    if (b1 & 0x01) v |= PadL1;
    if (b1 & 0x02) v |= PadR1;
    if (b1 & 0x04) v |= PadL2;
    if (b1 & 0x08) v |= PadR2;
    if (b1 & 0x10) v |= PadCreate;
    if (b1 & 0x20) v |= PadOptions;
    if (b1 & 0x40) v |= PadL3;
    if (b1 & 0x80) v |= PadR3;
    if (b2 & 0x01) v |= PadPS;
    buttons = v;
    stick = (LONG)(r[lx] | (r[lx + 1] << 8) | (r[lx + 2] << 16) | ((unsigned)r[lx + 3] << 24));
    return true;
}

// One report from the pad (or from the lab's padfeed command): logs which format arrives and the first press, then
// publishes the state.
static int g_padFormat;
static bool g_padPressed;
static double PadSeconds() { return GetTickCount64() / 1000.0 - g_padStartSeconds; }
static bool TakePadReport(int kind, const unsigned char* r, DWORD n) {
    LONG b, s;
    if (!ParsePadReport(kind, r, n, b, s)) return false;
    int format = (r[0] << 16) | (int)n;
    if (format != g_padFormat) {
        g_padFormat = format;
        const char* name = kind == 1 ? (r[0] == 0x11 ? "Bluetooth, full" : "USB or Bluetooth, short")
                         : r[0] == 0x31 ? "Bluetooth, full" : n == 64 ? "USB" : "Bluetooth, simple";
        Log("PAD report format: %s (ID %02x, %lu bytes) (%.1f s after the mod started)", name, r[0], n, PadSeconds());
    }
    if (!g_padPressed && (b & ~PadConnected)) {
        g_padPressed = true;
        Log("PAD first press, flags %05lx (%.1f s after the mod started)", b & ~PadConnected, PadSeconds());
    }
    g_padStick = s;
    g_padButtons = b;
    return true;
}
static void PadGone() {
    g_padKind = 0;
    g_padButtons = 0;
    g_padStick = (LONG)0x80808080;
    g_padFormat = 0;
    g_padPressed = false;
}

static int PadKindOf(USHORT vendor, USHORT product) {
    if (vendor != 0x054C) return 0;
    if (product == 0x0CE6 || product == 0x0DF2) return 2;                       // DualSense, DualSense Edge
    if (product == 0x05C4 || product == 0x09CC || product == 0x0BA0) return 1;  // DualShock 4 v1, v2, wireless adapter
    return 0;
}

static HANDLE OpenPad(int& kind) {
    GUID hid;
    HidD_GetHidGuid(&hid);
    HDEVINFO set = SetupDiGetClassDevsA(&hid, nullptr, nullptr, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (set == INVALID_HANDLE_VALUE) return INVALID_HANDLE_VALUE;
    HANDLE found = INVALID_HANDLE_VALUE;
    static bool loggedBusy;
    SP_DEVICE_INTERFACE_DATA d{sizeof(d)};
    for (DWORD i = 0; found == INVALID_HANDLE_VALUE && SetupDiEnumDeviceInterfaces(set, nullptr, &hid, i, &d); i++) {
        DWORD need = 0;
        SetupDiGetDeviceInterfaceDetailA(set, &d, nullptr, 0, &need, nullptr);
        if (!need) continue;
        std::vector<char> buf(need);
        auto det = (PSP_DEVICE_INTERFACE_DETAIL_DATA_A)buf.data();
        det->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_A);
        if (!SetupDiGetDeviceInterfaceDetailA(set, &d, det, need, nullptr, nullptr)) continue;
        // Identify without asking for read access, so keyboards and mice are never opened for reading.
        HANDLE q = CreateFileA(det->DevicePath, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
        if (q == INVALID_HANDLE_VALUE) continue;
        HIDD_ATTRIBUTES a{sizeof(a)};
        int k = HidD_GetAttributes(q, &a) ? PadKindOf(a.VendorID, a.ProductID) : 0;
        CloseHandle(q);
        if (!k) continue;
        HANDLE h = CreateFileA(det->DevicePath, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
        if (h == INVALID_HANDLE_VALUE) {
            if (!loggedBusy) Log("PAD %s found but another program holds it (error %lu). The menu uses the Xbox pad Steam Input presents instead.",
                                 k == 2 ? "DualSense" : "DualShock 4", GetLastError());
            loggedBusy = true;
            continue;
        }
        kind = k;
        found = h;
        // Bluetooth HID devices carry the HID-over-Bluetooth service ID in their path.
        std::string path = det->DevicePath;
        for (auto& c : path) c = (char)tolower((unsigned char)c);
        bool bluetooth = path.find("00001124-0000-1000-8000-00805f9b34fb") != std::string::npos || path.find("bthenum") != std::string::npos;
        Log("PAD %s connected over %s, %04x:%04x, read directly (%.1f s after the mod started)", k == 2 ? "DualSense" : "DualShock 4",
            bluetooth ? "Bluetooth" : "USB", a.VendorID, a.ProductID, GetTickCount64() / 1000.0 - g_padStartSeconds);
    }
    SetupDiDestroyDeviceInfoList(set);
    return found;
}

static DWORD WINAPI PadThread(void*) {
    unsigned char rep[256];
    for (;;) {
        int kind = 0;
        HANDLE h = OpenPad(kind);
        if (h == INVALID_HANDLE_VALUE) { Sleep(1000); continue; }
        g_padButtons = PadConnected;
        g_padKind = kind;
        OVERLAPPED ov{};
        ov.hEvent = CreateEventA(nullptr, TRUE, FALSE, nullptr);
        for (;;) {
            ResetEvent(ov.hEvent);
            DWORD got = 0;
            if (!ReadFile(h, rep, sizeof(rep), nullptr, &ov) && GetLastError() != ERROR_IO_PENDING) break;
            if (WaitForSingleObject(ov.hEvent, 1000) != WAIT_OBJECT_0) {
                CancelIo(h);
                GetOverlappedResult(h, &ov, &got, TRUE);
                continue;  // a Bluetooth pad's simple format is sent only on change: silence means nothing changed, a held button included
            }
            if (!GetOverlappedResult(h, &ov, &got, FALSE)) break;
            TakePadReport(kind, rep, got);
        }
        CloseHandle(ov.hEvent);
        CloseHandle(h);
        PadGone();
        Log("PAD %s disconnected (%.1f s after the mod started)", kind == 2 ? "DualSense" : "DualShock 4", GetTickCount64() / 1000.0 - g_padStartSeconds);
        Sleep(500);
    }
}

API void OriPad_Start() {
    if (InterlockedExchange(&g_padStarted, 1) == 0) {
        g_padStartSeconds = GetTickCount64() / 1000.0;
        HANDLE t = CreateThread(nullptr, 0, PadThread, nullptr, 0, nullptr);
        if (t) CloseHandle(t);
    }
}
API int OriPad_Buttons() { return (int)g_padButtons; }
API int OriPad_Kind() { return (int)g_padKind; }
API int OriPad_Stick() { return (int)g_padStick; }
// Lab test: parse a made-up report, returns the button flags or -1.
API int OriPad_ParseTest(int kind, const unsigned char* report, int length) {
    LONG b, s;
    return ParsePadReport(kind, report, (DWORD)length, b, s) ? (int)b : -1;
}
// Lab test: a made-up report drives the menu and the game through the same path as a real pad. Kind 0 unplugs it.
API int OriPad_Feed(int kind, const unsigned char* report, int length) {
    if (!kind) { PadGone(); return 0; }
    if (!TakePadReport(kind, report, (DWORD)length)) return -1;
    g_padKind = kind;
    return 0;
}

API void OriXR_SetSurround(int mode) {
    if (mode == 3 && g_surround != 3) g_ambPrimed = g_ambPrimed2 = false;  // do not start from an old scene's colours
    g_surround = mode;
}
API void OriXR_TestAmbientFail() { g_ambState = -1; }  // lab only: what a PC that cannot run Ambient would see
// 1: Ambient is being drawn, so the eye images may cover more than the stage. 0: not (yet). -1: it cannot run here.
API int OriXR_AmbientState() {
    if (g_ambState < 0 || g_projState < 0) return -1;
    return g_surround == 3 && g_ambState == 1 && g_activeLayer == 1 ? 1 : 0;
}
API void OriXR_SetReact(float react, float slowTime, float flash) { g_ambReact = react; g_ambSlowTime = slowTime; g_ambFlash = flash; }
API void OriXR_SetOverscan(float factor, float fade, float effects, float reach, float threshold) {
    g_overscan = factor; g_osFade = fade; g_osEffects = effects; g_osReach = reach; g_osThreshold = threshold;
}
API void OriXR_SetAmbient(float strength, float spread, float fill, float behind, float smoothing) {
    g_ambStrength = strength; g_ambSpread = spread; g_ambFill = fill; g_ambBehind = behind; g_ambSmooth = smoothing;
}
API int OriXR_CanSeeThrough() { return (g_canAlphaBlend || g_canAdditive) ? 1 : 0; }
API void OriXR_FailedLayers(char* out, int size) { strncpy_s(out, size, g_failedLayers, _TRUNCATE); }
API int OriXR_LastError() { return (int)g_lastXrError; }
// Lab test only: name a runtime manifest ("" removes the override), and allow or block the SteamVR fallback.
API void OriXR_TestRuntime(const char* manifest, int noFallback) {
    SetEnvironmentVariableA("XR_RUNTIME_JSON", manifest[0] ? manifest : nullptr);
    g_noFallback = noFallback;
}
API int OriXR_ActiveLayer() { return (int)g_activeLayer; }
API void OriXR_RuntimeInfo(char* runtime, int runtimeSize, char* system, int systemSize) {
    strncpy_s(runtime, runtimeSize, g_runtimeName, _TRUNCATE);
    strncpy_s(system, systemSize, g_systemName, _TRUNCATE);
}

// Call on the main thread before the init event. The textures must already exist in the Unity player.
API void OriXR_Start(void* left, void* right, int width, int height) {
    if (g_state != StateOff && g_state != StateFailed) return;
    g_src[0] = (ID3D11Texture2D*)left;
    g_src[1] = (ID3D11Texture2D*)right;
    g_w = width;
    g_h = height;
    g_state = StateStarting;
}

API int OriXR_BeginFrame(FrameInfo* out, void* left, void* right) {
    memset(out, 0, sizeof(*out));
    out->sessionState = (int)g_xrState;
    if (g_state != StateReady) return 0;
    XrEventDataBuffer ev{XR_TYPE_EVENT_DATA_BUFFER};
    while (p_poll(g_inst, &ev) == XR_SUCCESS) {
        if (ev.type == XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED) {
            auto* s = (XrEventDataSessionStateChanged*)&ev;
            g_xrState = (LONG)s->state;
            Log("session state %d", (int)s->state);
            if (s->state == XR_SESSION_STATE_READY) {
                XrSessionBeginInfo bi{XR_TYPE_SESSION_BEGIN_INFO};
                bi.primaryViewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
                XrResult r = p_beginSession(g_sess, &bi);
                Log("xrBeginSession: %d", (int)r);
                if (XR_SUCCEEDED(r)) g_running = 1;
            } else if (s->state == XR_SESSION_STATE_STOPPING) {
                g_running = 0;
                p_endSession(g_sess);
            }
        } else if (ev.type == XR_TYPE_EVENT_DATA_INSTANCE_LOSS_PENDING) {
            Log("the runtime is going away");
        }
        ev = XrEventDataBuffer{XR_TYPE_EVENT_DATA_BUFFER};
    }
    out->sessionState = (int)g_xrState;
    if (!g_running) return 0;

    XrFrameState fs{XR_TYPE_FRAME_STATE};
    XrResult r = p_waitFrame(g_sess, nullptr, &fs);
    if (XR_FAILED(r)) { Log("xrWaitFrame failed: %d", (int)r); return 0; }
    out->running = 1;
    out->shouldRender = fs.shouldRender ? 1 : 0;
    out->periodMs = (float)(fs.predictedDisplayPeriod / 1e6);
    PendingFrame f{fs.predictedDisplayTime, fs.predictedDisplayPeriod, fs.shouldRender != 0, {(ID3D11Texture2D*)left, (ID3D11Texture2D*)right}, false};
    if (fs.shouldRender) {
        XrViewLocateInfo li{XR_TYPE_VIEW_LOCATE_INFO};
        li.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
        li.displayTime = fs.predictedDisplayTime;
        li.space = g_space;
        XrViewState vs{XR_TYPE_VIEW_STATE};
        XrView views[2] = {XrView{XR_TYPE_VIEW}, XrView{XR_TYPE_VIEW}};
        uint32_t vc = 0;
        r = p_locate(g_sess, &li, &vs, 2, &vc, views);
        if (XR_SUCCEEDED(r) && vc == 2 && (vs.viewStateFlags & XR_VIEW_STATE_POSITION_VALID_BIT)) {
            out->viewsValid = 1;
            f.viewsValid = (vs.viewStateFlags & XR_VIEW_STATE_ORIENTATION_VALID_BIT) != 0;
            for (int e = 0; e < 2; e++) {
                f.pose[e] = views[e].pose;
                f.fov[e] = views[e].fov;
                auto& p = views[e].pose;
                out->eye[e] = {p.position.x, p.position.y, p.position.z, p.orientation.x, p.orientation.y, p.orientation.z, p.orientation.w,
                               views[e].fov.angleLeft, views[e].fov.angleRight, views[e].fov.angleUp, views[e].fov.angleDown};
            }
        }
    }
    {
        // The eye images for this frame are rendered from these same views, so they travel together.
        std::lock_guard<std::mutex> l(g_frameLock);
        for (auto t : f.src) if (t) t->AddRef();
        g_frames.push_back(f);
    }
    return 1;
}

API int OriXR_PopLog(char* buffer, int size) {
    std::lock_guard<std::mutex> l(g_logLock);
    if (g_log.empty()) return 0;
    strncpy_s(buffer, size, g_log.front().c_str(), _TRUNCATE);
    g_log.pop_front();
    return 1;
}

API void OriXR_Stats(unsigned int* frames, unsigned int* layers, unsigned int* skipped) {
    *frames = (unsigned int)g_submitted;
    *layers = (unsigned int)g_submittedLayers;
    *skipped = (unsigned int)g_skippedAcquire;
}
