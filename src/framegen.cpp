#include "framegen.h"

#include <d3dcompiler.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <utility>
#include <vector>

#include "framegen_shaders.h"

using winrt::check_hresult;

namespace {

const double kPauseGap = 0.25;       // 프레임 간격이 이보다 길면 게임이 멈췄던 것으로 보고 보간하지 않는다
const UINT kMinRegion = 64;          // 이보다 작은 영역은 움직임을 찾기 어려워 화면 전체로 만든다
const double kEvalPeriod = 1.0;      // 채점 주기 (초)
const double kSamplePeriod = 0.25;   // 화면 지도 표본 주기 (초)
const double kDisplayMargin = 0.002; // 프레임 도착 지연에 대비해 표시를 조금 더 늦춘다 (초)
// 외삽이 마지막 게임 프레임보다 앞서 나갈 수 있는 시간 (보통 프레임 간격의 배수).
// 예전에는 바로 앞 두 장의 간격의 75%까지였는데, 게임 프레임이 16ms 만에 두 장 붙어 온 뒤 50ms 비면
// 12ms만 나가고 멈췄다가 다음 프레임에서 건너뛰었다 (마인크래프트 30fps에서 멈춤 3.9%, 2칸 넘는 건너뜀 분당 141번).
const double kExtrapolateAhead = 1.0;
const double kMaxExtrapolateT = 4.0;   // 아주 짧은 쌍의 작은 움직임을 지나치게 늘리지 않는다

// 이번 쌍의 간격(pairGap) 단위로 나타낸 외삽 시점의 상한
double ExtrapolateLimit(double pairGap, double typical)
{
    if (pairGap <= 0 || typical <= 0) return 1.75;
    return std::clamp(1.0 + kExtrapolateAhead * typical / pairGap, 1.0, kMaxExtrapolateT);
}
const float kZeroBias = 0.002f;
const int kWideSearchLevel = 3;      // 1/8 영상에서 넓게 찾는다
const int kWideSearchRadius = 16;    // 원본 기준 약 128픽셀
const double kRifeBudget = 0.7;      // 신경망이 프레임 간격의 이 비율을 넘으면 입력 해상도를 낮춘다
const double kRifeEvalPeriod = 3.0;  // RIFE 채점 주기 (초). 신경망을 한 번 더 돌리므로 블록 매칭 채점(1초)보다 드물게
const double kSlowMoWarmup = 0.25;   // 슬로모션 녹화 직후 드라이버가 자리를 잡는 동안의 프레임은 쓰지 않는다 (초)
const double kLongGap = 2.5;         // 보통 간격의 이 배수를 넘는 쌍은 긴 간격으로 보고 추정 설정을 바꾼다
const float kDuplicateMse = 2e-7f;   // 1/4 영상의 한 묶음이 이보다 달라야 새 프레임으로 본다 (8비트 반올림 오차 수준)
// 영역 추천: 묶음의 차이가 이보다 크면 "바뀐 곳"으로 센다 (밝기 차이 약 1.6/255, 반올림 오차보다 충분히 크다).
// 3/255로 두었더니 어두운 마인크래프트에서 시점을 돌려도 칸마다 10~30%만 바뀐 것으로 나왔다.
const float kChangeMse = 4e-5f;
const double kChangeWindow = 10.0;   // 최근 이만큼(초)의 변화를 본다
const double kChangeMinSeconds = 5.0;  // 이보다 적게 모았으면 추천하지 않는다
// 실시간에서 GPU 결과를 기다리는 최대 시간 (초). GPU가 한가하면 이 안에 끝나 지연이 늘지 않고,
// RIFE가 GPU를 쓰고 있으면 기다리지 않고 다음 화면에서 다시 확인한다.
const double kQuickWait = 0.002;
const size_t kLagSamples = 30;       // 지연을 정할 때 보는 최근 값의 수
// 장면 전환: 움직임도 믿을 수 없고 제자리 무늬도 다른 칸이 이 비율을 넘으면 앞뒤 프레임이 서로 다른 장면이다.
const float kCutLowShare = 0.45f;
// 고르게 펴기: 캡처 시각은 화면 갱신에 맞춰져 실제로 그린 시각보다 최대 한 칸 늦다. 예측한 시각에서 이 비율만큼만 따라간다.
const double kPaceGain = 0.15;
const size_t kIntervalSamples = 12;  // 게임 프레임 간격을 정할 때 보는 최근 값의 수 (2, 3, 4장 주기의 배수)

double Seconds()
{
    LARGE_INTEGER counter, frequency;
    QueryPerformanceCounter(&counter);
    QueryPerformanceFrequency(&frequency);
    return double(counter.QuadPart) / double(frequency.QuadPart);
}

// GPU 작업을 바로 보내고, 끝났는지 짧게 확인한다.
template <class Done>
void WaitBriefly(ID3D11DeviceContext* ctx, Done done)
{
    ctx->Flush();
    const double until = Seconds() + kQuickWait;
    while (!done() && Seconds() < until) YieldProcessor();
}

float PsnrFromMse(float mse)
{
    return mse <= 1e-10f ? 100.0f : -10.0f * std::log10(mse);
}

}  // namespace

// framegen_shaders.h의 FgCB와 같은 레이아웃
struct FrameGen::Cb {
    int srcSize[2];
    int gridSize[2];
    int lvlSize[2];
    int prevGridSize[2];
    int cellLvl;
    int levelScale;
    int prevCellSrc;
    int cellSrc;
    int searchRadius;
    int coarsest;
    int finalPass;
    int hasHint;
    float smoothness;
    float t;
    float blendTol;
    float hintScale;
    int temporalGrid[2];
    int temporalCell;
    float zeroBias;
    int wideRadius;
    int features;
    int padding[2];
};

com_ptr<ID3D11ComputeShader> FrameGen::CreateCs(const char* entry)
{
    com_ptr<ID3DBlob> code, errors;
    HRESULT hr = D3DCompile(kFrameGenShaderSource, sizeof(kFrameGenShaderSource) - 1, "framegen.hlsl", nullptr, nullptr, entry,
                            "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, code.put(), errors.put());
    if (FAILED(hr)) {
        if (errors) fprintf(stderr, "%s\n", static_cast<const char*>(errors->GetBufferPointer()));
        check_hresult(hr);
    }
    com_ptr<ID3D11ComputeShader> cs;
    check_hresult(m_device->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, cs.put()));
    return cs;
}

FrameGen::FrameGen(ID3D11Device* device, ID3D11DeviceContext* context)
{
    m_device.copy_from(device);
    m_ctx.copy_from(context);

    m_csLuma = CreateCs("CSLuma");
    m_csDown = CreateCs("CSDown");
    m_csMatch = CreateCs("CSMatch");
    m_csConsist = CreateCs("CSConsist");
    m_csProject = CreateCs("CSProject");
    m_csFill = CreateCs("CSFill");
    m_csCompose = CreateCs("CSCompose");
    m_csBlend = CreateCs("CSBlend");
    m_csVisualize = CreateCs("CSVisualize");
    m_csMse = CreateCs("CSMse");
    m_csResize = CreateCs("CSResize");
    m_csRifeCompose = CreateCs("CSRifeCompose");
    m_csPaste = CreateCs("CSPaste");
    m_csStill = CreateCs("CSStill");
    m_csStillGrid = CreateCs("CSStillGrid");
    m_csCutStats = CreateCs("CSCutStats");

    D3D11_BUFFER_DESC bd = {};
    bd.ByteWidth = sizeof(Cb);
    bd.Usage = D3D11_USAGE_DYNAMIC;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    check_hresult(m_device->CreateBuffer(&bd, nullptr, m_cb.put()));

    D3D11_SAMPLER_DESC sd = {};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    check_hresult(m_device->CreateSamplerState(&sd, m_sampler.put()));

    D3D11_TEXTURE2D_DESC td = {};
    td.Width = kMapW;
    td.Height = kMapH;
    td.MipLevels = td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    check_hresult(m_device->CreateTexture2D(&td, nullptr, m_mapTex.put()));
    check_hresult(m_device->CreateShaderResourceView(m_mapTex.get(), nullptr, m_mapSrv.put()));

    auto makeTimer = [&](GpuTimer& timer) {
        D3D11_QUERY_DESC disjoint = { D3D11_QUERY_TIMESTAMP_DISJOINT, 0 };
        D3D11_QUERY_DESC stamp = { D3D11_QUERY_TIMESTAMP, 0 };
        for (auto& slot : timer.slots) {
            check_hresult(m_device->CreateQuery(&disjoint, slot.disjoint.put()));
            check_hresult(m_device->CreateQuery(&stamp, slot.begin.put()));
            check_hresult(m_device->CreateQuery(&stamp, slot.end.put()));
        }
    };
    makeTimer(m_timerEstimate);
    makeTimer(m_timerSynth);
}

void FrameGen::Reset()
{
    m_count = 0;
    m_pairValid = m_tripleValid = false;
    m_intervals.clear();
    m_interval = 0;
    m_held = nullptr;
    m_liveFlow = m_olderFlow = nullptr;
    m_pending.clear();
    m_evalCurrentGroup = -1;
    m_clock = m_lastRender = 0;
    m_rifePrevious.clear();
    m_rifePreviousSeq = -1;
    m_rifeReadbacks.clear();
    m_rifeTimes.clear();
    m_acceptLags.clear();
    m_rifeLags.clear();
    m_captureLeads.clear();
    m_captureLead = 0;
    m_stats.acceptLagMs = m_stats.rifeLagMs = 0;
    m_rifeLagMedianMs = 0;
    m_incoming = Incoming();
    m_evalJob.active = false;
    m_acceptedThisRender = false;
    for (auto& result : m_rifeResults) result.seq = -1;
    m_rifeEval = RifeEval();
    m_rifeEvalFlow.seq = -1;
    m_lastRifeEval = -1e9;
    for (auto& set : m_flowSets) set.hasHistory = false;
    m_cutChecks.clear();
    m_cutSeq = m_cutCounted = -1;
    ClearStill();
}

FrameGen::Target FrameGen::MakeTarget(UINT w, UINT h, DXGI_FORMAT format, bool uav)
{
    Target target;
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = w;
    td.Height = h;
    td.MipLevels = td.ArraySize = 1;
    td.Format = format;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE | (uav ? D3D11_BIND_UNORDERED_ACCESS : 0);
    check_hresult(m_device->CreateTexture2D(&td, nullptr, target.tex.put()));
    check_hresult(m_device->CreateShaderResourceView(target.tex.get(), nullptr, target.srv.put()));
    if (uav) check_hresult(m_device->CreateUnorderedAccessView(target.tex.get(), nullptr, target.uav.put()));
    return target;
}

void FrameGen::EnsureFrames(UINT fullW, UINT fullH, UINT rx, UINT ry, UINT rw, UINT rh)
{
    const bool region = rw > 0 && rh > 0 && (rw < fullW || rh < fullH);
    if (!region) rx = ry = 0;
    const UINT w = region ? rw : fullW;
    const UINT h = region ? rh : fullH;
    if (m_w == w && m_h == h && m_fullW == fullW && m_fullH == fullH && m_region == region && m_regionX == rx && m_regionY == ry &&
        m_frames[0].color)
        return;
    Reset();
    m_w = w;
    m_h = h;
    m_fullW = fullW;
    m_fullH = fullH;
    m_region = region;
    m_regionX = rx;
    m_regionY = ry;
    m_stats.workW = (int)w;
    m_stats.workH = (int)h;
    m_flowSets.clear();
    m_flowSets.reserve(8);  // 포인터가 바뀌지 않게 미리 잡아 둔다 (칸 크기는 3가지뿐)
    m_evalFlowSets.clear();
    m_evalFlowSets.reserve(8);
    m_change.clear();
    m_changeW = m_changeH = 0;
    m_changeSeconds = 0;
    m_changeTime = -1;

    for (int i = 0; i < kLevels; i++) {
        m_lvlW[i] = std::max(1u, w >> i);
        m_lvlH[i] = std::max(1u, h >> i);
    }
    for (Frame& f : m_frames) {
        Target color = MakeTarget(w, h, DXGI_FORMAT_B8G8R8A8_UNORM, false);
        f.color = color.tex;
        f.colorSrv = color.srv;
        f.full = nullptr;
        f.fullSrv = nullptr;
        if (region) {
            Target full = MakeTarget(fullW, fullH, DXGI_FORMAT_B8G8R8A8_UNORM, false);
            f.full = full.tex;
            f.fullSrv = full.srv;
        }
        for (int i = 0; i < kLevels; i++) {
            Target luma = MakeTarget(m_lvlW[i], m_lvlH[i], DXGI_FORMAT_R8_UNORM, true);
            f.lumaSrv[i] = luma.srv;
            f.lumaUav[i] = luma.uav;
        }
    }
    // 합성 결과. UAV는 BGRA를 지원하지 않지만 셰이더에서는 채널 순서가 같게 보인다.
    m_output = MakeTarget(w, h, DXGI_FORMAT_R8G8B8A8_UNORM, true);
    m_evalOutput = MakeTarget(w, h, DXGI_FORMAT_R8G8B8A8_UNORM, true);
    m_rifeEvalOutput = MakeTarget(w, h, DXGI_FORMAT_R8G8B8A8_UNORM, true);
    m_regionOutput = region ? MakeTarget(fullW, fullH, DXGI_FORMAT_R8G8B8A8_UNORM, true) : Target{};
    m_mse = MakeTarget((w + 7) / 8, (h + 7) / 8, DXGI_FORMAT_R32_FLOAT, true);
    m_duplicateMse = MakeTarget((m_lvlW[kDuplicateLevel] + 7) / 8, (m_lvlH[kDuplicateLevel] + 7) / 8, DXGI_FORMAT_R32_FLOAT, true);
    m_still = MakeTarget(w, h, DXGI_FORMAT_R32_UINT, true);
    m_stillGrid = MakeTarget((w + 7) / 8, (h + 7) / 8, DXGI_FORMAT_R32G32_FLOAT, true);
    m_stillUnion.assign((size_t)((w + 7) / 8) * ((h + 7) / 8), 0.0f);
    m_stillUnionW = (w + 7) / 8;
    m_stillUnionH = (h + 7) / 8;
    m_cutStats = MakeTarget(1, 1, DXGI_FORMAT_R32G32B32A32_FLOAT, true);
    ClearStill();
    m_stagingPool.clear();
}

FrameGen::FlowSet& FrameGen::GetFlowSet(int cellPx, bool eval)
{
    std::vector<FlowSet>& sets = eval ? m_evalFlowSets : m_flowSets;
    for (auto& set : sets)
        if (set.cellPx == cellPx) return set;

    FlowSet set;
    set.cellPx = cellPx;
    set.gridW = (m_w + cellPx - 1) / cellPx;
    set.gridH = (m_h + cellPx - 1) / cellPx;
    const DXGI_FORMAT flowFormat = DXGI_FORMAT_R32G32B32A32_FLOAT;
    for (int level = 0; level < kLevels; level++) {
        int cellSrc = std::max(cellPx, 4 << level);
        set.pass[level] = MakeTarget((m_w + cellSrc - 1) / cellSrc, (m_h + cellSrc - 1) / cellSrc, flowFormat, true);
    }
    for (int i = 0; i < 2; i++) {
        set.raw[i] = MakeTarget(set.gridW, set.gridH, flowFormat, true);
        set.flow[i] = MakeTarget(set.gridW, set.gridH, flowFormat, true);
        set.older[i] = MakeTarget(set.gridW, set.gridH, flowFormat, false);
    }
    set.splat = MakeTarget(set.gridW, set.gridH, DXGI_FORMAT_R32_UINT, true);
    set.motion = MakeTarget(set.gridW, set.gridH, flowFormat, true);
    sets.push_back(std::move(set));
    return sets.back();
}

FrameGen::Cb FrameGen::BaseCb(const FlowSet* set) const
{
    Cb cb = {};
    cb.srcSize[0] = (int)m_w;
    cb.srcSize[1] = (int)m_h;
    if (set) {
        cb.gridSize[0] = (int)set->gridW;
        cb.gridSize[1] = (int)set->gridH;
        cb.cellSrc = set->cellPx;
    }
    cb.zeroBias = kZeroBias;
    cb.features = m_features;
    return cb;
}

void FrameGen::Run(ID3D11ComputeShader* cs, std::initializer_list<ID3D11ShaderResourceView*> srvs, ID3D11UnorderedAccessView* uav,
                   const Cb& cb, UINT groupsX, UINT groupsY)
{
    D3D11_MAPPED_SUBRESOURCE mapped;
    check_hresult(m_ctx->Map(m_cb.get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped));
    memcpy(mapped.pData, &cb, sizeof(cb));
    m_ctx->Unmap(m_cb.get(), 0);

    ID3D11Buffer* buffer = m_cb.get();
    ID3D11SamplerState* sampler = m_sampler.get();
    m_ctx->CSSetShader(cs, nullptr, 0);
    m_ctx->CSSetConstantBuffers(0, 1, &buffer);
    m_ctx->CSSetSamplers(0, 1, &sampler);
    m_ctx->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
    m_ctx->CSSetShaderResources(0, (UINT)srvs.size(), srvs.begin());
    m_ctx->Dispatch(groupsX, groupsY, 1);

    // 다음 단계에서 같은 텍스처를 읽을 수 있도록 바로 풀어 준다.
    ID3D11ShaderResourceView* nullSrvs[6] = {};
    ID3D11UnorderedAccessView* nullUav = nullptr;
    m_ctx->CSSetShaderResources(0, (UINT)srvs.size(), nullSrvs);
    m_ctx->CSSetUnorderedAccessViews(0, 1, &nullUav, nullptr);
}

void FrameGen::BuildPyramid(Frame& f)
{
    Cb cb = BaseCb(nullptr);
    cb.lvlSize[0] = (int)m_lvlW[0];
    cb.lvlSize[1] = (int)m_lvlH[0];
    Run(m_csLuma.get(), { f.colorSrv.get() }, f.lumaUav[0].get(), cb, (m_lvlW[0] + 7) / 8, (m_lvlH[0] + 7) / 8);
    for (int i = 1; i < kLevels; i++) {
        cb.lvlSize[0] = (int)m_lvlW[i];
        cb.lvlSize[1] = (int)m_lvlH[i];
        // t0은 비워 두고 t1에 윗단계를 넣는다
        Run(m_csDown.get(), { nullptr, f.lumaSrv[i - 1].get() }, f.lumaUav[i].get(), cb, (m_lvlW[i] + 7) / 8, (m_lvlH[i] + 7) / 8);
    }
}

void FrameGen::Estimate(const Frame& a, const Frame& b, const FgParams& params, FlowSet& set, bool temporal, bool useMap, double interval)
{
    const int cellPx = params.cellPx;
    for (int dir = 0; dir < 2; dir++) {
        const Frame& ref = dir == 0 ? a : b;
        const Frame& tgt = dir == 0 ? b : a;

        int prevCell = 0;
        ID3D11ShaderResourceView* prevSrv = nullptr;
        int prevGrid[2] = { 0, 0 };
        for (int level = kLevels - 1; level >= 0; level--) {
            const int cellSrc = std::max(cellPx, 4 << level);
            Cb cb = BaseCb(nullptr);
            cb.gridSize[0] = (int)((m_w + cellSrc - 1) / cellSrc);
            cb.gridSize[1] = (int)((m_h + cellSrc - 1) / cellSrc);
            cb.lvlSize[0] = (int)m_lvlW[level];
            cb.lvlSize[1] = (int)m_lvlH[level];
            cb.prevGridSize[0] = prevGrid[0];
            cb.prevGridSize[1] = prevGrid[1];
            cb.cellLvl = cellSrc >> level;
            cb.levelScale = 1 << level;
            cb.prevCellSrc = prevCell;
            cb.cellSrc = cellSrc;
            cb.searchRadius = params.coarseRadius;
            cb.coarsest = level == kLevels - 1;
            cb.finalPass = level == 0;
            cb.hasHint = useMap;
            cb.wideRadius = level == kWideSearchLevel ? kWideSearchRadius : 0;
            cb.smoothness = params.smoothness;
            cb.hintScale = (float)(dir == 0 ? interval : -interval);
            ID3D11ShaderResourceView* temporalSrv = nullptr;
            if (temporal && set.hasHistory) {
                temporalSrv = set.flow[dir].srv.get();
                cb.temporalGrid[0] = (int)set.gridW;
                cb.temporalGrid[1] = (int)set.gridH;
                cb.temporalCell = cellPx;
            }

            const Target& out = level == 0 ? set.raw[dir] : set.pass[level];
            Run(m_csMatch.get(),
                { ref.lumaSrv[level].get(), tgt.lumaSrv[level].get(), prevSrv, temporalSrv, useMap ? m_mapSrv.get() : nullptr },
                out.uav.get(), cb, (cb.gridSize[0] + 3) / 4, (cb.gridSize[1] + 3) / 4);

            prevSrv = out.srv.get();
            prevCell = cellSrc;
            prevGrid[0] = cb.gridSize[0];
            prevGrid[1] = cb.gridSize[1];
        }
    }

    for (int dir = 0; dir < 2; dir++) {
        Cb cb = BaseCb(&set);
        Run(m_csConsist.get(), { set.raw[dir].srv.get(), set.raw[1 - dir].srv.get() }, set.flow[dir].uav.get(), cb,
            (set.gridW + 7) / 8, (set.gridH + 7) / 8);
    }
    set.hasHistory = true;
}

void FrameGen::Project(const FlowSet& set, float t)
{
    const UINT zero[4] = {};
    m_ctx->ClearUnorderedAccessViewUint(set.splat.uav.get(), zero);

    Cb cb = BaseCb(&set);
    cb.t = t;
    Run(m_csProject.get(), { set.flow[0].srv.get(), set.flow[1].srv.get() }, set.splat.uav.get(), cb, (set.gridW + 7) / 8,
        (set.gridH + 7) / 8);
    Run(m_csFill.get(), { set.splat.srv.get() }, set.motion.uav.get(), cb, (set.gridW + 7) / 8, (set.gridH + 7) / 8);
}

void FrameGen::Synthesize(const Frame& a, const Frame& b, const FlowSet& set, float t, const FgParams& params, ID3D11UnorderedAccessView* out)
{
    Project(set, t);
    Cb cb = BaseCb(&set);
    cb.t = t;
    cb.blendTol = params.blendTol;
    Run(m_csCompose.get(),
        { a.colorSrv.get(), b.colorSrv.get(), set.motion.srv.get(), set.flow[0].srv.get(), set.flow[1].srv.get(), m_still.srv.get() }, out, cb,
        (m_w + 7) / 8, (m_h + 7) / 8);
}

void FrameGen::SetProfile(GameProfile* profile)
{
    if (profile && !profile->stillSessionBegun) {
        // 확대를 새로 시작했다: 이번 확대에서 찾는 상자는 처음부터 모은다.
        profile->BeginStillSession();
        std::fill(m_stillUnion.begin(), m_stillUnion.end(), 0.0f);
        m_stillMoving = 0;
        m_lastStillGrid = -1;
        m_stillFound.clear();
    }
    if (profile != m_profile) m_stillSeedPending = true;
    m_profile = profile;
}

void FrameGen::SeedStill()
{
    if (!m_still.tex || !m_profile || !(m_features & FG_FEATURE_UIBOX) || m_profile->stillBase.empty()) return;
    const float aspect = m_fullH ? (float)m_fullW / (float)m_fullH : 0;
    std::vector<uint32_t> init((size_t)m_w * m_h, 0);
    bool any = false;
    for (const StillBox& b : m_profile->stillBase) {
        // 화면 비율이 다르면 UI 위치가 달라졌을 수 있으므로 미리 채우지 않는다 (확대하면서 다시 확인한다).
        if (b.confidence < 1.0f || std::abs(b.aspect - aspect) > 0.02f * aspect) continue;
        const int x0 = std::max(0, (int)std::floor(b.x * m_fullW) - (int)m_regionX);
        const int y0 = std::max(0, (int)std::floor(b.y * m_fullH) - (int)m_regionY);
        const int x1 = std::min((int)m_w, (int)std::ceil((b.x + b.w) * m_fullW) - (int)m_regionX);
        const int y1 = std::min((int)m_h, (int)std::ceil((b.y + b.h) * m_fullH) - (int)m_regionY);
        for (int y = y0; y < y1; y++)
            for (int x = x0; x < x1; x++) init[(size_t)y * m_w + x] = 160u << 24;
        any |= x1 > x0 && y1 > y0;
    }
    if (any) m_ctx->UpdateSubresource(m_still.tex.get(), 0, nullptr, init.data(), m_w * sizeof(uint32_t), 0);
}

void FrameGen::QueueStillGrid(double elapsed)
{
    if (!m_stillGrid.uav) return;
    Cb cb = BaseCb(nullptr);
    cb.gridSize[0] = (int)m_stillUnionW;
    cb.gridSize[1] = (int)m_stillUnionH;
    Run(m_csStillGrid.get(), { m_still.srv.get() }, m_stillGrid.uav.get(), cb, (m_stillUnionW + 7) / 8, (m_stillUnionH + 7) / 8);
    Pending p;
    p.staging = GetStaging(m_stillUnionW, m_stillUnionH, DXGI_FORMAT_R32G32_FLOAT);
    m_ctx->CopyResource(p.staging.get(), m_stillGrid.tex.get());
    p.kind = 2;
    p.w = m_stillUnionW;
    p.h = m_stillUnionH;
    p.interval = elapsed;
    m_pending.push_back(std::move(p));
}

void FrameGen::ProcessStillGrid(const float* data, UINT w, UINT h, UINT rowPitchFloats, double elapsed)
{
    if (w != m_stillUnionW || h != m_stillUnionH || !m_fullW || !m_fullH) return;
    double moving = 0;
    for (UINT y = 0; y < h; y++)
        for (UINT x = 0; x < w; x++) {
            const float* v = data + (size_t)y * rowPitchFloats + x * 2;
            float& u = m_stillUnion[(size_t)y * w + x];
            u = std::max(u, v[0]);
            moving += v[1];
        }
    // 화면의 10% 넘게 움직였으면 움직인 시간으로 센다 (리듬게임은 레인만 움직여 평균이 낮다).
    m_stillMoving += std::min(1.0, moving / ((double)w * h) * 10.0) * elapsed;

    // 증거가 있는 묶음을 한 칸씩 넓혀 이어진 덩어리로 묶는다 (하트 열처럼 사이가 조금 뜬 UI는 상자 하나로).
    std::vector<uint8_t> mark((size_t)w * h), grown((size_t)w * h);
    for (size_t i = 0; i < mark.size(); i++) mark[i] = m_stillUnion[i] >= 0.25f;
    for (UINT y = 0; y < h; y++)
        for (UINT x = 0; x < w; x++) {
            bool g = false;
            for (int dy = -1; dy <= 1 && !g; dy++)
                for (int dx = -1; dx <= 1 && !g; dx++) {
                    const int qx = (int)x + dx, qy = (int)y + dy;
                    g = qx >= 0 && qy >= 0 && qx < (int)w && qy < (int)h && mark[(size_t)qy * w + qx];
                }
            grown[(size_t)y * w + x] = g;
        }
    std::vector<int> label((size_t)w * h, -1);
    std::vector<StillBox> found;
    std::vector<int> stack;
    for (UINT start = 0; start < w * h; start++) {
        if (!grown[start] || label[start] >= 0) continue;
        int x0 = (int)w, y0 = (int)h, x1 = -1, y1 = -1, cells = 0;
        stack.assign(1, (int)start);
        label[start] = 1;
        while (!stack.empty()) {
            const int i = stack.back();
            stack.pop_back();
            const int x = i % (int)w, y = i / (int)w;
            if (mark[i]) {
                x0 = std::min(x0, x);
                y0 = std::min(y0, y);
                x1 = std::max(x1, x);
                y1 = std::max(y1, y);
                cells++;
            }
            for (int dy = -1; dy <= 1; dy++)
                for (int dx = -1; dx <= 1; dx++) {
                    const int qx = x + dx, qy = y + dy;
                    if (qx < 0 || qy < 0 || qx >= (int)w || qy >= (int)h) continue;
                    const int q = qy * (int)w + qx;
                    if (grown[q] && label[q] < 0) {
                        label[q] = 1;
                        stack.push_back(q);
                    }
                }
        }
        // 너무 작은 덩어리는 우연히 같았던 곳으로, 화면의 15%를 넘는 덩어리는 UI가 아니라 단색 배경(하늘 등)으로 본다.
        const int area = (x1 - x0 + 1) * (y1 - y0 + 1);
        if (cells < 3 || area > 0.15 * w * h) continue;
        StillBox b;
        const float px0 = (float)(m_regionX + x0 * 8), py0 = (float)(m_regionY + y0 * 8);
        const float px1 = (float)(m_regionX + std::min((UINT)(x1 + 1) * 8, m_w)), py1 = (float)(m_regionY + std::min((UINT)(y1 + 1) * 8, m_h));
        b.x = px0 / m_fullW;
        b.y = py0 / m_fullH;
        b.w = (px1 - px0) / m_fullW;
        b.h = (py1 - py0) / m_fullH;
        found.push_back(b);
    }
    m_stillFound = found;
    if (m_profile) m_profile->UpdateStillSession(found, m_stillMoving, (float)m_fullW / (float)m_fullH);
}

std::vector<StillBox> FrameGen::TestStillGrid(double elapsed)
{
    QueueStillGrid(elapsed);
    while (!m_pending.empty()) {
        Pending& p = m_pending.front();
        D3D11_MAPPED_SUBRESOURCE mapped;
        check_hresult(m_ctx->Map(p.staging.get(), 0, D3D11_MAP_READ, 0, &mapped));
        if (p.kind == 2)
            ProcessStillGrid(static_cast<const float*>(mapped.pData), p.w, p.h, (UINT)(mapped.RowPitch / sizeof(float)), p.interval);
        m_ctx->Unmap(p.staging.get(), 0);
        RecycleStaging(std::move(p.staging));
        m_pending.pop_front();
    }
    return m_stillFound;
}

void FrameGen::UpdateStill(const Frame& a, const Frame& b, const FlowSet& set)
{
    if (!m_still.uav) return;
    if (m_stillSeedPending) {
        m_stillSeedPending = false;
        SeedStill();
    }
    Cb cb = BaseCb(&set);
    Run(m_csStill.get(), { a.colorSrv.get(), b.colorSrv.get(), set.flow[0].srv.get() }, m_still.uav.get(), cb, (m_w + 7) / 8, (m_h + 7) / 8);
}

void FrameGen::ClearStill()
{
    if (!m_still.uav) return;
    const UINT zero[4] = {};
    m_ctx->ClearUnorderedAccessViewUint(m_still.uav.get(), zero);
    m_stillSeedPending = true;
}

void FrameGen::RunCutStats(const Frame& a, const Frame& b, const FlowSet& set)
{
    Cb cb = BaseCb(&set);
    cb.lvlSize[0] = (int)m_lvlW[2];
    cb.lvlSize[1] = (int)m_lvlH[2];
    Run(m_csCutStats.get(), { set.flow[0].srv.get(), a.lumaSrv[2].get(), b.lumaSrv[2].get() }, m_cutStats.uav.get(), cb, 1, 1);
}

void FrameGen::QueueCutCheck(const Frame& a, const Frame& b, const FlowSet& set, long long seq)
{
    RunCutStats(a, b, set);
    CutCheck check;
    check.staging = GetStaging(1, 1, DXGI_FORMAT_R32G32B32A32_FLOAT);
    check.seq = seq;
    m_ctx->CopyResource(check.staging.get(), m_cutStats.tex.get());
    m_cutChecks.push_back(std::move(check));
}

void FrameGen::PollCutChecks(bool block)
{
    while (!m_cutChecks.empty()) {
        CutCheck& check = m_cutChecks.front();
        D3D11_MAPPED_SUBRESOURCE mapped;
        if (m_ctx->Map(check.staging.get(), 0, D3D11_MAP_READ, block ? 0 : D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped) != S_OK) return;
        const float low = static_cast<const float*>(mapped.pData)[0];
        m_ctx->Unmap(check.staging.get(), 0);
        if (low > kCutLowShare) m_cutSeq = check.seq;
        RecycleStaging(std::move(check.staging));
        m_cutChecks.pop_front();
    }
}

float FrameGen::CutScore(const Frame& a, const Frame& b, const FlowSet& set)
{
    RunCutStats(a, b, set);
    auto staging = GetStaging(1, 1, DXGI_FORMAT_R32G32B32A32_FLOAT);
    m_ctx->CopyResource(staging.get(), m_cutStats.tex.get());
    D3D11_MAPPED_SUBRESOURCE mapped;
    check_hresult(m_ctx->Map(staging.get(), 0, D3D11_MAP_READ, 0, &mapped));
    const float low = static_cast<const float*>(mapped.pData)[0];
    m_ctx->Unmap(staging.get(), 0);
    RecycleStaging(staging);
    return low;
}

void FrameGen::Blend(const Frame& a, const Frame& b, float t, ID3D11UnorderedAccessView* out)
{
    Cb cb = BaseCb(nullptr);
    cb.t = t;
    Run(m_csBlend.get(), { a.colorSrv.get(), b.colorSrv.get() }, out, cb, (m_w + 7) / 8, (m_h + 7) / 8);
}

com_ptr<ID3D11Texture2D> FrameGen::GetStaging(UINT w, UINT h, DXGI_FORMAT format)
{
    for (size_t i = 0; i < m_stagingPool.size(); i++) {
        D3D11_TEXTURE2D_DESC td;
        m_stagingPool[i]->GetDesc(&td);
        if (td.Width == w && td.Height == h && td.Format == format) {
            auto tex = m_stagingPool[i];
            m_stagingPool.erase(m_stagingPool.begin() + i);
            return tex;
        }
    }
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = w;
    td.Height = h;
    td.MipLevels = td.ArraySize = 1;
    td.Format = format;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_STAGING;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    com_ptr<ID3D11Texture2D> tex;
    check_hresult(m_device->CreateTexture2D(&td, nullptr, tex.put()));
    return tex;
}

void FrameGen::RecycleStaging(com_ptr<ID3D11Texture2D> tex)
{
    if (m_stagingPool.size() < 12) m_stagingPool.push_back(std::move(tex));
}

void FrameGen::QueueMse(ID3D11ShaderResourceView* x, ID3D11ShaderResourceView* y, int group, int index, int kind)
{
    D3D11_TEXTURE2D_DESC td;
    m_mse.tex->GetDesc(&td);
    Cb cb = BaseCb(nullptr);
    cb.gridSize[0] = (int)td.Width;
    cb.gridSize[1] = (int)td.Height;
    Run(m_csMse.get(), { x, y }, m_mse.uav.get(), cb, (td.Width + 3) / 4, (td.Height + 3) / 4);

    Pending p;
    p.staging = GetStaging(td.Width, td.Height, td.Format);
    m_ctx->CopyResource(p.staging.get(), m_mse.tex.get());
    p.kind = kind;
    p.evalGroup = group;
    p.evalIndex = index;
    p.w = td.Width;
    p.h = td.Height;
    m_pending.push_back(std::move(p));
}

float FrameGen::MseFromStaging(ID3D11Texture2D* staging, UINT w, UINT h)
{
    D3D11_MAPPED_SUBRESOURCE mapped;
    check_hresult(m_ctx->Map(staging, 0, D3D11_MAP_READ, 0, &mapped));
    double sum = 0;
    for (UINT y = 0; y < h; y++) {
        auto row = reinterpret_cast<const float*>(static_cast<const char*>(mapped.pData) + (size_t)y * mapped.RowPitch);
        for (UINT x = 0; x < w; x++) sum += row[x];
    }
    m_ctx->Unmap(staging, 0);
    return (float)(sum / ((size_t)w * h));
}

FgParams FrameGen::Effective(const FgParams& params, const FgOptions& options) const
{
    FgParams p = params;
    if (options.quality == FG_QUALITY_FAST) p.cellPx = std::max(p.cellPx, 8);
    else if (options.quality == FG_QUALITY_HIGH) {
        p.cellPx = 4;
        p.coarseRadius = std::max(p.coarseRadius, 16);
    }
    return p;
}

// 게임이 잠깐 멈칫해 간격이 길어진 쌍은 물체가 많이 움직이고, 사라지거나 새로 나타나는 내용도 많다.
// 칸을 키워 주변을 더 보고, 벡터 차이 벌점을 낮춰 큰 움직임이 주변 값에 끌려가지 않게 한다.
// 칸 16은 DJMAX에서 더 좋았지만 움직이는 배경 위의 고정 UI가 5dB 나빠져 8로 정했다 (docs/frame-generation-plan.md).
// 보통 간격에서는 오히려 나빠 쓰지 않는다.
bool FrameGen::IsLongGap(double gap, double typical)
{
    return typical > 0 && gap > typical * kLongGap;
}

FgParams FrameGen::ForLongGap(FgParams p)
{
    p.cellPx = std::max(p.cellPx, 8);
    p.smoothness = std::min(p.smoothness, 0.0004f);
    return p;
}

void FrameGen::UpdateMapTexture()
{
    if (!m_profile || m_mapUploaded == m_profile->mapSamples) return;
    m_mapUploaded = m_profile->mapSamples;
    std::vector<float> data((size_t)kMapW * kMapH * 4);
    for (size_t i = 0; i < m_profile->map.size(); i++) {
        const MapCell& m = m_profile->map[i];
        // 움직이는 일이 드문 칸은 후보를 내지 않는다 (0 후보와 같아진다)
        bool useful = m.activity > 0.1f && m.coherence > 0.4f;
        data[i * 4] = useful ? m.vx : 0;
        data[i * 4 + 1] = useful ? m.vy : 0;
        data[i * 4 + 2] = m.stillness;
        data[i * 4 + 3] = m.activity;
    }
    m_ctx->UpdateSubresource(m_mapTex.get(), 0, nullptr, data.data(), kMapW * 4 * sizeof(float), 0);
}

FgParams FrameGen::LearnedParams(const FgOptions& options) const
{
    return m_profile ? m_profile->Learner(options.method == FG_METHOD_EXTRAPOLATE).params : FgParams{};
}

void FrameGen::RunEvaluation(const FgOptions& options)
{
    if (!m_profile) return;
    const Frame& f2 = m_frames[0];
    const Frame& f1 = m_frames[1];
    const Frame& f0 = m_frames[2];
    const bool mapReady = options.useMap && m_profile->mapSamples >= 20;
    const bool extrapolate = options.method == FG_METHOD_EXTRAPOLATE;
    const FgLearner& learner = m_profile->Learner(extrapolate);

    EvalJob job;
    job.extrapolate = extrapolate;
    job.mapReady = mapReady;
    job.params[0] = Effective(learner.params, options);
    job.params[1] = Effective(learner.Candidate(), options);
    if (extrapolate) {
        // 외삽: 실시간과 같이 앞의 두 장(f0, f1)만 보고 다음 게임 프레임(f2)의 시각까지 예측한 뒤 진짜 f2와 비교한다.
        // 기준은 프레임 생성이 없을 때와 같은 "f1 그대로"다.
        job.gap = f1.time - f0.time;
        if (job.gap <= 0 || f2.time <= f1.time) {
            m_evalCurrentGroup = -1;
            return;
        }
        job.t = (float)std::min(1.0 + (f2.time - f1.time) / job.gap, ExtrapolateLimit(job.gap, m_interval));
    } else {
        // 보간: 가운데 프레임을 가리고 양옆 프레임으로 만들어 본다. 간격이 2배이므로 절대 점수보다 비교에 쓴다.
        job.gap = f2.time - f0.time;
    }
    m_evalCurrentGroup = ++m_evalGroup;
    m_evalFilled = 0;
    m_evalExtrapolate = extrapolate;
    job.active = true;
    m_evalJob = job;
    // 테스트는 한 번에 끝낸다 (결과가 실행마다 같도록). 실시간은 다음 화면부터 나눠 돌린다.
    if (!m_realtime)
        while (m_evalJob.active) RunEvaluationStep();
}

void FrameGen::RunEvaluationStep()
{
    EvalJob& job = m_evalJob;
    const Frame& f2 = m_frames[job.shift];
    const Frame& f1 = m_frames[job.shift + 1];
    const Frame& f0 = m_frames[job.shift + 2];
    // 단계 0, 1: 지금 학습값으로 움직임 찾기, 합성과 비교. 단계 2, 3: 후보 값으로 같은 일과 기준 비교.
    // 한 단계가 움직임 찾기나 합성 하나뿐이라 한 화면에 더하는 시간이 짧다 (1280x720에서 2ms 안쪽).
    // 채점 전용 격자를 써서 실시간 움직임을 덮어쓰지 않는다.
    const int i = job.step / 2;
    const bool estimate = job.step % 2 == 0;
    const FgParams& params = job.params[i];
    FlowSet& set = GetFlowSet(params.cellPx, true);
    const Frame& a = f0;
    const Frame& b = job.extrapolate ? f1 : f2;
    if (estimate) {
        Estimate(a, b, params, set, false, job.mapReady && params.useMap, job.gap);
    } else if (job.extrapolate) {
        Synthesize(a, b, set, job.t, params, m_evalOutput.uav.get());
        QueueMse(m_evalOutput.srv.get(), f2.colorSrv.get(), m_evalCurrentGroup, i);
        if (i == 1) QueueMse(f1.colorSrv.get(), f2.colorSrv.get(), m_evalCurrentGroup, 2);
    } else {
        Synthesize(a, b, set, 0.5f, params, m_evalOutput.uav.get());
        QueueMse(m_evalOutput.srv.get(), f1.colorSrv.get(), m_evalCurrentGroup, i);
        if (i == 1) {
            Blend(f0, f2, 0.5f, m_evalOutput.uav.get());
            QueueMse(m_evalOutput.srv.get(), f1.colorSrv.get(), m_evalCurrentGroup, 2);
        }
    }
    if (++job.step >= 4) job.active = false;
}

void FrameGen::QueueFlowSample(const FlowSet& set, double interval)
{
    Pending p;
    p.staging = GetStaging(set.gridW, set.gridH, DXGI_FORMAT_R32G32B32A32_FLOAT);
    m_ctx->CopyResource(p.staging.get(), set.flow[0].tex.get());
    p.kind = 1;
    p.w = set.gridW;
    p.h = set.gridH;
    p.interval = interval;
    m_pending.push_back(std::move(p));
}

void FrameGen::PollReadbacks()
{
    while (!m_pending.empty()) {
        Pending& p = m_pending.front();
        D3D11_MAPPED_SUBRESOURCE mapped;
        HRESULT hr = m_ctx->Map(p.staging.get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped);
        if (hr == DXGI_ERROR_WAS_STILL_DRAWING) return;
        check_hresult(hr);

        if (p.kind == 0) {
            double sum = 0;
            for (UINT y = 0; y < p.h; y++) {
                auto row = reinterpret_cast<const float*>(static_cast<const char*>(mapped.pData) + (size_t)y * mapped.RowPitch);
                for (UINT x = 0; x < p.w; x++) sum += row[x];
            }
            float mse = (float)(sum / ((size_t)p.w * p.h));
            if (p.evalGroup == m_evalCurrentGroup) {
                m_evalScores[p.evalIndex] = PsnrFromMse(mse);
                if (++m_evalFilled == 3 && m_profile) {
                    m_profile->Learner(m_evalExtrapolate).AddEvaluation(m_evalScores[0], m_evalScores[1], m_evalScores[2], m_profile->mapSamples);
                    // 같은 프레임의 RIFE 채점과 짝짓는다 (지금 학습값의 블록 매칭 점수).
                    if (m_rifeEval.active && m_rifeEval.group == p.evalGroup) {
                        m_rifeEval.blockDb = m_evalScores[0];
                        FinishRifeEval();
                    }
                }
            }
        } else if (p.kind == 3) {
            double sum = 0;
            for (UINT y = 0; y < p.h; y++) {
                auto row = reinterpret_cast<const float*>(static_cast<const char*>(mapped.pData) + (size_t)y * mapped.RowPitch);
                for (UINT x = 0; x < p.w; x++) sum += row[x];
            }
            if (m_rifeEval.active && m_rifeEval.group == p.evalGroup) {
                m_rifeEval.rifeDb = PsnrFromMse((float)(sum / ((size_t)p.w * p.h)));
                FinishRifeEval();
            }
        } else if (p.kind == 2) {
            ProcessStillGrid(static_cast<const float*>(mapped.pData), p.w, p.h, (UINT)(mapped.RowPitch / sizeof(float)), p.interval);
        } else if (m_profile) {
            m_profile->AddFlowSample(static_cast<const float*>(mapped.pData), (int)p.w, (int)p.h,
                                     (int)(mapped.RowPitch / sizeof(float)), p.interval);
        }
        m_ctx->Unmap(p.staging.get(), 0);
        RecycleStaging(std::move(p.staging));
        m_pending.pop_front();
    }
}

void FrameGen::TimerBegin(GpuTimer& timer)
{
    TimerPoll(timer);
    auto& slot = timer.slots[timer.next];
    if (slot.pending) {
        timer.active = -1;  // 아직 결과가 안 나온 칸이 있으면 이번에는 재지 않는다
        return;
    }
    timer.active = timer.next;
    timer.next = (timer.next + 1) % (int)timer.slots.size();
    m_ctx->Begin(slot.disjoint.get());
    m_ctx->End(slot.begin.get());
}

void FrameGen::TimerEnd(GpuTimer& timer)
{
    if (timer.active < 0) return;
    auto& slot = timer.slots[timer.active];
    m_ctx->End(slot.end.get());
    m_ctx->End(slot.disjoint.get());
    slot.pending = true;
    timer.active = -1;
}

void FrameGen::TimerPoll(GpuTimer& timer)
{
    for (auto& slot : timer.slots) {
        if (!slot.pending) continue;
        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT info;
        UINT64 begin, end;
        if (m_ctx->GetData(slot.disjoint.get(), &info, sizeof(info), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK) continue;
        if (m_ctx->GetData(slot.begin.get(), &begin, sizeof(begin), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK) continue;
        if (m_ctx->GetData(slot.end.get(), &end, sizeof(end), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK) continue;
        slot.pending = false;
        if (!info.Disjoint && info.Frequency) {
            double ms = double(end - begin) * 1000.0 / double(info.Frequency);
            timer.ms = timer.ms <= 0 ? ms : timer.ms * 0.9 + ms * 0.1;
        }
    }
}

// 게임이 그리지 않았는데도 캡처 프레임이 올 수 있다 (30fps 게임에서 60번씩).
// 이것을 진짜 프레임으로 세면 프레임 간격이 틀어지고 멈춘 프레임 사이를 보간하게 되므로 걸러 낸다.
// 작은 결과 하나만 기다려 읽는다. 이 판단이 늦으면 다음 프레임까지 밀리므로 비동기로 하지 않는다.
com_ptr<ID3D11Texture2D> FrameGen::QueueDuplicate(const Frame& a, const Frame& b)
{
    D3D11_TEXTURE2D_DESC td;
    m_duplicateMse.tex->GetDesc(&td);
    Cb cb = BaseCb(nullptr);
    cb.srcSize[0] = (int)m_lvlW[kDuplicateLevel];
    cb.srcSize[1] = (int)m_lvlH[kDuplicateLevel];
    cb.gridSize[0] = (int)td.Width;
    cb.gridSize[1] = (int)td.Height;
    Run(m_csMse.get(), { a.lumaSrv[kDuplicateLevel].get(), b.lumaSrv[kDuplicateLevel].get() }, m_duplicateMse.uav.get(), cb,
        (td.Width + 3) / 4, (td.Height + 3) / 4);

    auto staging = GetStaging(td.Width, td.Height, td.Format);
    m_ctx->CopyResource(staging.get(), m_duplicateMse.tex.get());
    return staging;
}

bool FrameGen::ReadDuplicate(ID3D11Texture2D* staging, bool block, bool& same, double time)
{
    D3D11_TEXTURE2D_DESC td;
    staging->GetDesc(&td);
    D3D11_MAPPED_SUBRESOURCE mapped;
    HRESULT hr = m_ctx->Map(staging, 0, D3D11_MAP_READ, block ? 0 : D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped);
    if (hr == DXGI_ERROR_WAS_STILL_DRAWING) return false;
    check_hresult(hr);
    same = true;
    float peak = 0;
    for (UINT y = 0; y < td.Height; y++) {
        auto row = reinterpret_cast<const float*>(static_cast<const char*>(mapped.pData) + (size_t)y * mapped.RowPitch);
        for (UINT x = 0; x < td.Width; x++) peak = std::max(peak, row[x]);
    }
    same = peak <= kDuplicateMse;
    // 영역 추천: 새 게임 프레임이면 묶음마다 바뀌었는지를 최근 kChangeWindow초의 지수 평균으로 쌓는다.
    if (time >= 0 && !same) {
        if (m_changeW != (int)td.Width || m_changeH != (int)td.Height) {
            m_changeW = (int)td.Width;
            m_changeH = (int)td.Height;
            m_change.assign((size_t)m_changeW * m_changeH, 0.0f);
            m_changeTime = -1;
            m_changeSeconds = 0;
        }
        const double dt = m_changeTime < 0 ? 0 : std::clamp(time - m_changeTime, 0.0, 0.25);
        m_changeTime = time;
        if (dt > 0) {
            // 시간에 따라 가중치를 주므로 게임 fps와 상관없이 "바뀐 시간의 비율"이 된다.
            const float a = (float)(1.0 - std::exp(-dt / kChangeWindow));
            for (int y = 0; y < m_changeH; y++) {
                auto row = reinterpret_cast<const float*>(static_cast<const char*>(mapped.pData) + (size_t)y * mapped.RowPitch);
                for (int x = 0; x < m_changeW; x++) {
                    float& c = m_change[(size_t)y * m_changeW + x];
                    c += a * ((row[x] > kChangeMse ? 1.0f : 0.0f) - c);
                }
            }
            m_changeSeconds = std::min(kChangeWindow * 3, m_changeSeconds + dt);
        }
    }
    m_ctx->Unmap(staging, 0);
    return true;
}

std::vector<float> FrameGen::ChangeRates(int& w, int& h) const
{
    w = m_changeW;
    h = m_changeH;
    // 처음 몇 초는 0에서 출발한 평균이 덜 찼으므로 모은 시간만큼 키워 비율로 맞춘다.
    const float fill = (float)(1.0 - std::exp(-std::min(m_changeSeconds, kChangeWindow * 3) / kChangeWindow));
    std::vector<float> rate(m_change.size());
    for (size_t i = 0; i < rate.size(); i++) rate[i] = fill > 0 ? m_change[i] / fill : 0;
    return rate;
}

void FrameGen::ResetChange()
{
    m_change.clear();
    m_changeW = m_changeH = 0;
    m_changeSeconds = 0;
    m_changeTime = -1;
}

FrameGen::RegionAdvice FrameGen::RecommendRegion(float out[4], double minSeconds) const
{
    if (m_change.empty() || m_changeSeconds < std::max(minSeconds, kChangeMinSeconds)) return REGION_NOT_ENOUGH;
    int gw, gh;
    const std::vector<float> rate = ChangeRates(gw, gh);
    std::vector<float> sorted = rate;
    std::sort(sorted.begin(), sorted.end());
    const float high = sorted[std::min(sorted.size() - 1, sorted.size() * 95 / 100)];
    if (high < 0.05f) return REGION_STILL;  // 거의 움직이지 않았다

    // 자주 바뀐 칸(상위 5% 칸의 40% 이상)을 이웃끼리 묶고, 바뀐 양의 합이 가장 큰 덩어리를 고른다.
    // 리듬게임이면 노트가 내려오는 건반, 다른 덩어리는 점수 글자나 배경 영상의 일부인 경우가 많다.
    const float threshold = std::max(0.03f, high * 0.4f);
    const int w = m_changeW, h = m_changeH;
    // 자주 바뀐 칸이 화면의 60%를 넘으면 (시점이 움직이는 게임) 좁힐 곳이 없다.
    const size_t busy = (size_t)std::count_if(rate.begin(), rate.end(), [&](float r) { return r >= threshold; });
    if (busy >= rate.size() * 6 / 10) return REGION_EVERYWHERE;
    std::vector<int> label((size_t)w * h, -1);
    int bestLabel = -1;
    float bestSum = 0;
    int bestBox[4] = {};
    int next = 0;
    std::vector<int> stack;
    for (int start = 0; start < w * h; start++) {
        if (label[start] >= 0 || rate[start] < threshold) continue;
        float sum = 0;
        int box[4] = { w, h, -1, -1 };
        stack.assign(1, start);
        label[start] = next;
        while (!stack.empty()) {
            const int i = stack.back();
            stack.pop_back();
            const int x = i % w, y = i / w;
            sum += rate[i];
            box[0] = std::min(box[0], x);
            box[1] = std::min(box[1], y);
            box[2] = std::max(box[2], x);
            box[3] = std::max(box[3], y);
            for (int dy = -1; dy <= 1; dy++)
                for (int dx = -1; dx <= 1; dx++) {
                    const int nx = x + dx, ny = y + dy;
                    if (nx < 0 || ny < 0 || nx >= w || ny >= h) continue;
                    const int j = ny * w + nx;
                    if (label[j] < 0 && rate[j] >= threshold) {
                        label[j] = next;
                        stack.push_back(j);
                    }
                }
        }
        if (sum > bestSum) {
            bestSum = sum;
            bestLabel = next;
            std::copy(box, box + 4, bestBox);
        }
        next++;
    }
    if (bestLabel < 0) return REGION_STILL;

    // 가장자리에서 들어오는 물체가 잘리지 않게 한 칸씩 넓힌다. 묶음 하나는 작업 영역의 8/kDuplicateLevel배 축소 영상의 8x8이다.
    const double cell = 8.0 * (1 << kDuplicateLevel);
    double x0 = std::max(0.0, (bestBox[0] - 1) * cell), y0 = std::max(0.0, (bestBox[1] - 1) * cell);
    double x1 = std::min((double)m_w, (bestBox[2] + 2) * cell), y1 = std::min((double)m_h, (bestBox[3] + 2) * cell);
    if ((x1 - x0) * (y1 - y0) >= 0.85 * m_w * m_h) return REGION_EVERYWHERE;
    // 작업 영역 좌표를 게임 화면 전체의 비율로 바꾼다 (이미 영역을 지정했으면 그 안에서 더 좁힌다).
    out[0] = (float)((m_regionX + x0) / m_fullW);
    out[1] = (float)((m_regionY + y0) / m_fullH);
    out[2] = (float)((x1 - x0) / m_fullW);
    out[3] = (float)((y1 - y0) / m_fullH);
    return REGION_OK;
}

bool FrameGen::IsDuplicate(const Frame& a, const Frame& b)
{
    auto staging = QueueDuplicate(a, b);
    bool same = false;
    ReadDuplicate(staging.get(), true, same);
    RecycleStaging(std::move(staging));
    return same;
}

void FrameGen::ResolveIncoming(bool block)
{
    if (!m_incoming.waiting) return;
    bool same = false;
    if (m_incoming.staging) {
        if (!ReadDuplicate(m_incoming.staging.get(), block, same, m_incoming.time)) return;
        RecycleStaging(std::move(m_incoming.staging));
    }
    m_incoming.waiting = false;
    if (m_realtime) PushLag(m_acceptLags, Seconds() - m_incoming.pushed, m_stats.acceptLagMs);
    if (same) {
        // 영역 안이 같아도 영역 밖은 바뀌었을 수 있으므로 최신 프레임의 전체 화면은 새것으로 바꿔 둔다.
        if (m_region) m_ctx->CopyResource(m_frames[0].full.get(), m_frames[kFrames - 1].full.get());
        m_stats.duplicates++;
        return;
    }
    AcceptIncoming(m_incoming.time, m_incoming.options);
}

double FrameGen::PushLag(std::deque<double>& lags, double lag, double& statMs)
{
    lags.push_back(lag);
    if (lags.size() > kLagSamples) lags.pop_front();
    // 최근 값 중 두 번째로 큰 값: 가끔 튀는 한 번에 끌려가지 않으면서 대부분을 기다릴 수 있다.
    std::vector<double> sorted(lags.begin(), lags.end());
    std::sort(sorted.begin(), sorted.end());
    statMs = sorted[sorted.size() >= 2 ? sorted.size() - 2 : 0] * 1000.0;
    return sorted[sorted.size() / 2] * 1000.0;  // 중앙값
}

void FrameGen::PushFrame(ID3D11Texture2D* source, UINT w, UINT h, double time, const FgOptions& options)
{
    // 영역은 화면 안으로 자른다. 너무 작으면 움직임을 찾을 수 없으므로 화면 전체로 되돌린다.
    UINT rx = (UINT)std::clamp(options.regionX, 0, (int)w), ry = (UINT)std::clamp(options.regionY, 0, (int)h);
    UINT rw = (UINT)std::clamp(options.regionW, 0, (int)(w - rx)), rh = (UINT)std::clamp(options.regionH, 0, (int)(h - ry));
    if (rw < kMinRegion || rh < kMinRegion) rw = rh = 0;
    EnsureFrames(w, h, rx, ry, rw, rh);

    // 빈 슬롯이 하나뿐이므로, 앞 캡처의 중복 검사 결과를 아직 못 받았으면 지금 기다린다.
    // 앞 캡처는 한 화면 이상 전에 보냈으므로 대개 이미 끝나 있다.
    if (m_incoming.waiting) ResolveIncoming(true);

    // 빈 슬롯에 받아 보고, 앞 프레임과 같으면 버린다.
    Frame& incoming = m_frames[kFrames - 1];
    if (m_region) {
        const D3D11_BOX box = { m_regionX, m_regionY, 0, m_regionX + m_w, m_regionY + m_h, 1 };
        m_ctx->CopySubresourceRegion(incoming.color.get(), 0, 0, 0, 0, source, 0, &box);
        m_ctx->CopyResource(incoming.full.get(), source);
    } else {
        m_ctx->CopyResource(incoming.color.get(), source);
    }
    BuildPyramid(incoming);
    m_incoming.waiting = true;
    m_incoming.time = time;
    m_incoming.pushed = Seconds();
    if (m_realtime) {
        // Windows.Graphics.Capture의 캡처 시각은 그 장면이 화면에 표시될 시각이라 넘기는 지금보다 한 화면쯤 앞설 수 있다.
        // 외삽은 표시 시계를 지금에 두므로, 이만큼 앞서지 않으면 최신 프레임 시각에 겨우 닿아 앞으로 나가지 못한다.
        m_captureLeads.push_back(time - m_incoming.pushed);
        if (m_captureLeads.size() > kLagSamples) m_captureLeads.pop_front();
        std::vector<double> sorted(m_captureLeads.begin(), m_captureLeads.end());
        std::nth_element(sorted.begin(), sorted.begin() + sorted.size() / 2, sorted.end());
        m_captureLead = sorted[sorted.size() / 2];
    }
    m_incoming.options = options;
    m_incoming.staging = m_count > 0 ? QueueDuplicate(incoming, m_frames[0]) : nullptr;
    if (!m_realtime) {
        ResolveIncoming(true);
        return;
    }
    // 실시간: GPU가 RIFE로 바쁘면 결과를 기다리지 않고 화면을 그릴 때 다시 확인한다.
    WaitBriefly(m_ctx.get(), [&] {
        ResolveIncoming(false);
        return !m_incoming.waiting;
    });
}

void FrameGen::AcceptIncoming(double time, const FgOptions& options)
{
    std::rotate(m_frames.begin(), m_frames.end() - 1, m_frames.end());
    Frame& f = m_frames[0];
    f.time = time;
    m_stats.realFrames++;
    f.seq = m_stats.realFrames;
    m_count = std::min(m_count + 1, kFrames - 1);
    m_learn = options.learn;
    m_useRife = WantRife(options);
    m_stats.rifeAuto = options.generator == FG_GENERATOR_AUTO && options.method == FG_METHOD_INTERPOLATE ? (m_useRife ? 1 : 0) : -1;
    m_acceptedThisRender = true;
    // 진행 중인 채점의 프레임은 한 칸씩 밀린다. 가장 오래된 f0이 남은 마지막 칸에 오면 더 기다리지 않고 지금 끝낸다
    // (게임 fps가 주사율에 가까워 새 프레임이 없는 화면이 드물 때). 다음 프레임을 받으면 f0이 빈 슬롯으로 밀려 덮어써진다.
    if (m_evalJob.active && ++m_evalJob.shift + 2 >= kFrames - 2)
        while (m_evalJob.active) RunEvaluationStep();

    const double gap = m_count >= 2 ? time - m_frames[1].time : 0;
    m_tripleValid = m_pairValid && gap > 0 && gap < kPauseGap;
    m_pairValid = m_count >= 2 && gap > 0 && gap < kPauseGap;

    const bool pacing = (m_features & FG_FEATURE_PACING) != 0;
    if (m_pairValid) {
        m_intervals.push_back(gap);
        if (m_intervals.size() > (pacing ? kIntervalSamples : 9)) m_intervals.pop_front();
        std::vector<double> sorted(m_intervals.begin(), m_intervals.end());
        std::nth_element(sorted.begin(), sorted.begin() + sorted.size() / 2, sorted.end());
        const double median = sorted[sorted.size() / 2];
        m_interval = median;
        if (pacing && sorted.size() >= 5) {
            // 캡처 간격은 화면 갱신의 배수로만 나온다. 60Hz에서 45fps 게임은 16.7, 16.7, 33.3ms가 되풀이되어 중앙값이 16.7ms라
            // "넣을 자리 없음"으로 프레임 생성을 쉬었고, 40fps는 16.7과 33.3이 번갈아 중앙값이 오락가락했다.
            // 평균을 쓰되, 평균의 1.75배가 넘는 간격(게임이 한 장 이상 빠뜨림)은 빼고 다시 낸다. 중앙값의 배수로 거르면
            // 50fps의 정상 간격 33.3ms(중앙값 16.7ms의 2배)까지 빠졌고, 가장 긴 것을 하나 빼는 방법도 같은 이유로 평균이 낮아졌다.
            double sum = 0;
            for (double g : sorted) sum += g;
            const double mean = sum / sorted.size();
            double kept = 0;
            int n = 0;
            for (double g : sorted)
                if (g < mean * 1.75) {
                    kept += g;
                    n++;
                }
            m_interval = n > 0 ? kept / n : mean;
        }
        m_stats.realFps = 1.0 / m_interval;
    }
    // 표시에 쓰는 시각: 앞 프레임에서 보통 간격만큼 지난 자리를 예측하고 캡처 시각 쪽으로 조금만 따라간다.
    // 게임이 고르게 그려도 캡처 시각은 화면 갱신에 맞춰 들쭉날쭉해, 그대로 쓰면 생성 프레임의 움직임이 빨라졌다 느려졌다 했다.
    f.showTime = time;
    if (pacing && m_pairValid && !IsLongGap(gap, m_interval)) {
        // 게임이 한 장 이상 빠뜨린 간격(보통 간격의 1.75배 이상)은 그만큼 건너뛴 자리를 예측한다.
        // 들쭉날쭉한 캡처 간격은 60Hz의 50fps에서도 1.67배까지라 여기에 걸리지 않는다.
        const double ratio = gap / m_interval;
        const double steps = ratio >= 1.75 ? std::round(ratio) : 1.0;
        const double predicted = m_frames[1].showTime + steps * m_interval;
        const double tick = 1.0 / std::max(options.refreshHz, 1.0);
        double smoothed = predicted + kPaceGain * (time - predicted);
        smoothed = std::clamp(smoothed, time - tick, time);  // 캡처는 그린 뒤 다음 화면 갱신이므로 캡처 시각보다 늦을 수 없다
        smoothed = std::max(smoothed, m_frames[1].showTime + 0.25 * m_interval);
        f.showTime = std::min(smoothed, time);
    }

    // 채점과 다음 추정이 flow를 덮어쓰기 전에 지금 쌍의 움직임을 옮겨 둔다. 이 쌍은 이제 한 쌍 앞이 된다.
    m_olderFlow = nullptr;
    if (m_tripleValid && m_liveFlow) {
        for (int i = 0; i < 2; i++) m_ctx->CopyResource(m_liveFlow->older[i].tex.get(), m_liveFlow->flow[i].tex.get());
        m_olderFlow = m_liveFlow;
    }

    TimerBegin(m_timerEstimate);
    if (m_pairValid) {
        UpdateMapTexture();
        FgParams params = Effective(LearnedParams(options), options);
        const bool longGap = IsLongGap(gap, m_interval);
        if (longGap) params = ForLongGap(params);
        FlowSet& set = GetFlowSet(params.cellPx);
        const bool useMap = options.useMap && params.useMap && m_profile && m_profile->mapSamples >= 20;

        if (options.learn && m_profile && m_tripleValid && !m_evalJob.active && time - m_lastEvalTime >= kEvalPeriod) {
            m_lastEvalTime = time;
            RunEvaluation(options);
            // RIFE도 같은 프레임으로 채점한다 (블록 매칭보다 드물게).
            if (RifeScoring(options) && time - m_lastRifeEval >= kRifeEvalPeriod && StartRifeEval(options, time)) m_lastRifeEval = time;
        }

        // 긴 간격의 격자에 남은 이전 움직임은 오래전 것이므로 힌트로 쓰지 않는다.
        Estimate(m_frames[1], m_frames[0], params, set, !longGap, useMap, gap);
        m_liveFlow = &set;
        if (m_features & FG_FEATURE_STILL) {
            UpdateStill(m_frames[1], m_frames[0], set);
            // 고정 UI 상자는 5초마다 작은 격자로 읽어 묶는다 (결과는 기다리지 않고 다음 화면들에서 받는다).
            if ((m_features & FG_FEATURE_UIBOX) && options.learn && m_profile) {
                if (m_lastStillGrid < 0) m_lastStillGrid = time;
                else if (time - m_lastStillGrid >= 5.0) {
                    QueueStillGrid(std::min(time - m_lastStillGrid, 10.0));
                    m_lastStillGrid = time;
                }
            }
        }
        if (m_features & FG_FEATURE_CUT) {
            QueueCutCheck(m_frames[1], m_frames[0], set, f.seq);
            if (!m_realtime) PollCutChecks(true);
        }

        // 화면 지도 표본은 보통 간격의 움직임에서만 뽑는다.
        if (!longGap && options.learn && m_profile && time - m_lastSampleTime >= kSamplePeriod) {
            m_lastSampleTime = time;
            QueueFlowSample(set, gap);
            if (time - m_lastGenreUpdate >= 5.0) {
                m_lastGenreUpdate = time;
                m_profile->UpdateGenre();
            }
        }
    } else {
        m_liveFlow = nullptr;
    }
    TimerEnd(m_timerEstimate);
    m_stats.estimateMs = m_timerEstimate.ms;

    // RIFE: 다음 표시가 시작되기 전에 결과가 오도록 프레임이 오는 대로 넘긴다.
    // 자동 방식에서 블록 매칭을 쓰는 동안에도 채점을 위해 신경망을 준비해 둔다 (실시간 요청은 RIFE를 쓸 때만).
    if (options.method == FG_METHOD_INTERPOLATE && (m_useRife || RifeScoring(options))) {
        EnsureRife(options.quality, m_useRife);
        if (m_useRife && m_rife && m_rife->GetState() == RifeEngine::STATE_READY) {
            if (m_realtime) {
                RifeQueue(f, m_stats.realFrames);
            } else {
                std::vector<float> current = RifePrepare(f);
                if (m_pairValid && m_rifePrevious.size() == current.size())
                    m_rife->Submit(m_stats.realFrames, m_rifePrevious, current, (int)m_rifeW, (int)m_rifeH);
                m_rifePrevious = std::move(current);
            }
        }
    }
}

bool FrameGen::EnsureRife(int quality, bool adapt)
{
    if (!m_rife) {
        const std::wstring directory = RifeEngine::DefaultDirectory();
        m_rife = std::make_unique<RifeEngine>(directory);
    }

    // 프레임 간격 안에 끝나지 못하면 입력을 한 단계씩 줄인다.
    static const int kLadder[] = { 576, 384, 256, 192, 128 };
    if (adapt && m_rife->GetState() == RifeEngine::STATE_READY && m_rife->ResultCount() >= 8 && m_interval > 0 &&
        m_rife->AverageMs() > m_interval * 1000.0 * kRifeBudget) {
        for (int height : kLadder) {
            if (height < (int)m_rifeH) {
                m_rifeHeightLimit = height;
                break;
            }
        }
    }

    // 입력 크기: 품질에 따른 높이에 맞추고 64의 배수로 맞춘다. 원본보다 크게 하지는 않는다.
    // 게임별 학습이 이 게임에 맞는 높이를 골랐으면(또는 시험 중이면) 그 높이를 쓴다.
    const int qualityHeight = RifeQualityHeight(quality);
    const int wanted = m_learn && m_profile ? m_profile->rife.Wanted(qualityHeight) : qualityHeight;
    int target = std::min(wanted, m_rifeHeightLimit);
    int h = std::max(64, std::min(target, (int)m_h + 63) / 64 * 64);
    int w = std::max(64, (int)std::lround((double)m_w / m_h * h / 64.0) * 64);
    m_rife->SetInputSize(w, h);

    // 새 크기의 세션이 준비될 때까지는 엔진이 지금 처리할 수 있는 크기로 입력을 만든다.
    int activeW = 0, activeH = 0;
    if (!m_rife->ActiveSize(activeW, activeH)) return false;
    m_stats.rifeHeight = activeH;
    if ((UINT)activeW != m_rifeW || (UINT)activeH != m_rifeH) {
        m_rifeW = activeW;
        m_rifeH = activeH;
        m_rifeInput = MakeTarget(activeW, activeH, DXGI_FORMAT_R8G8B8A8_UNORM, true);
        m_rifePrevious.clear();
        m_rifePreviousSeq = -1;
    }
    return activeW == w && activeH == h;
}

std::vector<float> FrameGen::RifePrepare(const Frame& f)
{
    Cb cb = BaseCb(nullptr);
    cb.lvlSize[0] = (int)m_rifeW;
    cb.lvlSize[1] = (int)m_rifeH;
    Run(m_csResize.get(), { f.colorSrv.get() }, m_rifeInput.uav.get(), cb, (m_rifeW + 7) / 8, (m_rifeH + 7) / 8);

    auto staging = GetStaging(m_rifeW, m_rifeH, DXGI_FORMAT_R8G8B8A8_UNORM);
    m_ctx->CopyResource(staging.get(), m_rifeInput.tex.get());
    D3D11_MAPPED_SUBRESOURCE mapped;
    check_hresult(m_ctx->Map(staging.get(), 0, D3D11_MAP_READ, 0, &mapped));
    std::vector<float> out = RifeConvert(mapped);
    m_ctx->Unmap(staging.get(), 0);
    RecycleStaging(staging);
    return out;
}

void FrameGen::RifeQueue(const Frame& f, long long seq)
{
    Cb cb = BaseCb(nullptr);
    cb.lvlSize[0] = (int)m_rifeW;
    cb.lvlSize[1] = (int)m_rifeH;
    Run(m_csResize.get(), { f.colorSrv.get() }, m_rifeInput.uav.get(), cb, (m_rifeW + 7) / 8, (m_rifeH + 7) / 8);
    RifeReadback r;
    r.staging = GetStaging(m_rifeW, m_rifeH, DXGI_FORMAT_R8G8B8A8_UNORM);
    m_ctx->CopyResource(r.staging.get(), m_rifeInput.tex.get());
    r.seq = seq;
    r.pairValid = m_pairValid;
    r.w = m_rifeW;
    r.h = m_rifeH;
    m_rifeReadbacks.push_back(std::move(r));
    m_rifeTimes.emplace_back(seq, f.time);
    if (m_rifeTimes.size() > 8) m_rifeTimes.pop_front();
    WaitBriefly(m_ctx.get(), [&] {
        RifePoll(false);
        return m_rifeReadbacks.empty();
    });
}

void FrameGen::RifePoll(bool block)
{
    while (!m_rifeReadbacks.empty()) {
        RifeReadback& r = m_rifeReadbacks.front();
        D3D11_MAPPED_SUBRESOURCE mapped;
        HRESULT hr = m_ctx->Map(r.staging.get(), 0, D3D11_MAP_READ, block ? 0 : D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped);
        if (hr == DXGI_ERROR_WAS_STILL_DRAWING) return;
        check_hresult(hr);
        // 읽는 동안 입력 크기가 바뀌었으면 버린다.
        if (r.w == m_rifeW && r.h == m_rifeH && m_rife && m_rife->GetState() == RifeEngine::STATE_READY) {
            std::vector<float> current = RifeConvert(mapped);
            if (r.pairValid && m_rifePreviousSeq == r.seq - 1 && m_rifePrevious.size() == current.size())
                m_rife->Submit(r.seq, m_rifePrevious, current, (int)r.w, (int)r.h);
            m_rifePrevious = std::move(current);
            m_rifePreviousSeq = r.seq;
        }
        m_ctx->Unmap(r.staging.get(), 0);
        RecycleStaging(std::move(r.staging));
        m_rifeReadbacks.pop_front();
    }
}

std::vector<float> FrameGen::RifeConvert(const D3D11_MAPPED_SUBRESOURCE& mapped) const
{
    // RIFE는 BGR 순서로 학습됐다. 평면 3채널로 나눈다.
    const size_t pixels = (size_t)m_rifeW * m_rifeH;
    std::vector<float> out(pixels * 3);
    for (UINT y = 0; y < m_rifeH; y++) {
        auto row = static_cast<const uint8_t*>(mapped.pData) + (size_t)y * mapped.RowPitch;
        const size_t base = (size_t)y * m_rifeW;
        for (UINT x = 0; x < m_rifeW; x++) {
            out[base + x] = row[x * 4 + 2] / 255.0f;
            out[pixels + base + x] = row[x * 4 + 1] / 255.0f;
            out[pixels * 2 + base + x] = row[x * 4] / 255.0f;
        }
    }
    return out;
}

int FrameGen::RifeQualityHeight(int quality)
{
    static const int kHeights[FG_QUALITY_COUNT] = { 256, 384, 576 };
    return kHeights[std::clamp(quality, 0, FG_QUALITY_COUNT - 1)];
}

bool FrameGen::WantRife(const FgOptions& options) const
{
    if (options.method != FG_METHOD_INTERPOLATE) return false;
    if (options.generator == FG_GENERATOR_RIFE) return true;
    if (options.generator != FG_GENERATOR_AUTO || !m_profile || !m_profile->rife.prefer || !m_rife) return false;
    if (m_rife->GetState() != RifeEngine::STATE_READY) return false;
    // 이 게임에서 RIFE가 더 좋아도 신경망이 실시간 예산을 넘으면 블록 매칭을 쓴다 (그동안 학습이 더 작은 입력을 시험한다).
    return m_rife->ResultCount() < 4 || m_interval <= 0 || m_rife->AverageMs() <= m_interval * 1000.0 * kRifeBudget;
}

bool FrameGen::RifeScoring(const FgOptions& options) const
{
    return options.learn && m_profile && options.method == FG_METHOD_INTERPOLATE && options.generator != FG_GENERATOR_BLOCK;
}

const FrameGen::Frame* FrameGen::FindFrame(long long seq) const
{
    for (int i = 0; i < m_count; i++)
        if (m_frames[i].seq == seq) return &m_frames[i];
    return nullptr;
}

com_ptr<ID3D11Texture2D> FrameGen::QueueRifeInput(const Frame& f)
{
    Cb cb = BaseCb(nullptr);
    cb.lvlSize[0] = (int)m_rifeW;
    cb.lvlSize[1] = (int)m_rifeH;
    Run(m_csResize.get(), { f.colorSrv.get() }, m_rifeInput.uav.get(), cb, (m_rifeW + 7) / 8, (m_rifeH + 7) / 8);
    auto staging = GetStaging(m_rifeW, m_rifeH, DXGI_FORMAT_R8G8B8A8_UNORM);
    m_ctx->CopyResource(staging.get(), m_rifeInput.tex.get());
    return staging;
}

// f0, f2를 RIFE로 섞어 가린 f1과 비교한다. 블록 매칭 채점(RunEvaluation)을 시작한 바로 뒤에 같은 세 장으로 부른다.
bool FrameGen::StartRifeEval(const FgOptions& options, double time)
{
    if (m_rifeEval.active && time - m_rifeEval.started < 3.0) return false;
    m_rifeEval = RifeEval();
    if (m_rife) {
        RifeEngine::Result stale;
        m_rife->TakeEvalResult(stale);  // 그만둔 채점의 결과가 남아 있으면 버린다
    }
    if (!m_rife || m_rife->GetState() != RifeEngine::STATE_READY || m_rife->EvalBusy() || m_evalCurrentGroup < 0 || m_count < 3) return false;
    int activeW = 0, activeH = 0;
    if (!m_rife->ActiveSize(activeW, activeH) || m_rifeW == 0 || (UINT)activeW != m_rifeW || (UINT)activeH != m_rifeH) return false;
    const Frame& f0 = m_frames[2];
    const Frame& f1 = m_frames[1];
    const Frame& f2 = m_frames[0];
    RifeEval& e = m_rifeEval;
    e.active = true;
    e.group = m_evalCurrentGroup;
    e.tag = ++m_rifeEvalTag;
    e.seqA = f0.seq;
    e.seqRef = f1.seq;
    e.seqB = f2.seq;
    e.w = m_rifeW;
    e.h = m_rifeH;
    e.qualityHeight = RifeQualityHeight(options.quality);
    e.started = time;
    if (!m_realtime) {
        // 테스트는 기다려서 바로 끝낸다. 블록 매칭 점수는 Render에서 읽은 뒤 짝지어진다.
        RifeEngine::Result r;
        if (!m_rife->RunEvalBlocking(e.tag, RifePrepare(f0), RifePrepare(f2), (int)e.w, (int)e.h, r)) {
            e.active = false;
            return false;
        }
        UploadFlow(m_rifeEvalFlow, r);
        RifeCompose(f0, f2, m_rifeEvalFlow, 0.5f, m_rifeEvalOutput.uav.get());
        e.rifeDb = BlockingMsePsnr(m_rifeEvalOutput.srv.get(), f1.colorSrv.get());
        e.composed = true;
        FinishRifeEval();
        return true;
    }
    e.stagingA = QueueRifeInput(f0);
    e.stagingB = QueueRifeInput(f2);
    return true;
}

void FrameGen::PollRifeEval()
{
    RifeEval& e = m_rifeEval;
    if (!e.active || !m_rife) return;
    if (!e.submitted) {
        // 입력 두 장을 읽어 오면 신경망에 넘긴다. 그동안 입력 크기가 바뀌었으면 버린다.
        D3D11_MAPPED_SUBRESOURCE ma, mb;
        HRESULT ha = m_ctx->Map(e.stagingA.get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &ma);
        if (ha == DXGI_ERROR_WAS_STILL_DRAWING) return;
        check_hresult(ha);
        HRESULT hb = m_ctx->Map(e.stagingB.get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mb);
        if (hb == DXGI_ERROR_WAS_STILL_DRAWING) {
            m_ctx->Unmap(e.stagingA.get(), 0);
            return;
        }
        check_hresult(hb);
        const bool sameSize = e.w == m_rifeW && e.h == m_rifeH;
        std::vector<float> a, b;
        if (sameSize) {
            a = RifeConvert(ma);
            b = RifeConvert(mb);
        }
        m_ctx->Unmap(e.stagingA.get(), 0);
        m_ctx->Unmap(e.stagingB.get(), 0);
        RecycleStaging(std::move(e.stagingA));
        RecycleStaging(std::move(e.stagingB));
        if (!sameSize) {
            e.active = false;
            return;
        }
        m_rife->SubmitEval(e.tag, std::move(a), std::move(b), (int)e.w, (int)e.h);
        e.submitted = true;
        return;
    }
    if (e.composed) return;
    RifeEngine::Result r;
    if (!m_rife->TakeEvalResult(r)) {
        if (!m_rife->EvalBusy()) e.active = false;  // 크기가 맞지 않아 신경망이 버렸다
        return;
    }
    const Frame* f0 = FindFrame(e.seqA);
    const Frame* f1 = FindFrame(e.seqRef);
    const Frame* f2 = FindFrame(e.seqB);
    if (r.seq != e.tag || !f0 || !f1 || !f2) {
        e.active = false;  // 결과가 늦어 프레임이 이미 밀려났다
        return;
    }
    UploadFlow(m_rifeEvalFlow, r);
    RifeCompose(*f0, *f2, m_rifeEvalFlow, 0.5f, m_rifeEvalOutput.uav.get());
    QueueMse(m_rifeEvalOutput.srv.get(), f1->colorSrv.get(), e.group, 0, 3);
    e.composed = true;
}

void FrameGen::FinishRifeEval()
{
    RifeEval& e = m_rifeEval;
    if (!e.active || e.rifeDb < 0 || e.blockDb < 0 || !m_profile) return;
    // 세션을 만든 직후의 몇 번은 느리게 나오므로 결과가 쌓이기 전에는 시간으로 판단하지 않는다.
    const bool onTime = !m_rife || m_interval <= 0 || m_rife->ResultCount() < 8 || m_rife->AverageMs() <= m_interval * 1000.0 * kRifeBudget;
    m_profile->rife.AddEvaluation(e.rifeDb, e.blockDb, (int)e.h, e.qualityHeight, onTime);
    m_stats.rifeEvals++;
    e.active = false;
}

void FrameGen::UploadFlow(RifeFlow& slot, const RifeEngine::Result& result)
{
    if ((UINT)result.w != slot.w || (UINT)result.h != slot.h) {
        slot.w = result.w;
        slot.h = result.h;
        slot.planes = MakeTarget(result.w, result.h * 5, DXGI_FORMAT_R32_FLOAT, false);
    }
    slot.seq = result.seq;
    m_ctx->UpdateSubresource(slot.planes.tex.get(), 0, nullptr, result.planes.data(), result.w * sizeof(float), 0);
}

void FrameGen::RifeUpload(const RifeEngine::Result& result)
{
    std::swap(m_rifeResults[0], m_rifeResults[1]);
    UploadFlow(m_rifeResults[0], result);
}

void FrameGen::RifeCompose(const Frame& a, const Frame& b, const RifeFlow& rife, float t, ID3D11UnorderedAccessView* out)
{
    Cb cb = BaseCb(nullptr);
    cb.t = t;
    cb.lvlSize[0] = (int)rife.w;
    cb.lvlSize[1] = (int)rife.h;
    Run(m_csRifeCompose.get(), { a.colorSrv.get(), b.colorSrv.get(), rife.planes.srv.get(), nullptr, nullptr, m_still.srv.get() }, out, cb,
        (m_w + 7) / 8, (m_h + 7) / 8);
}

const FrameGen::RifeFlow* FrameGen::FindRife(long long seq) const
{
    for (const RifeFlow& result : m_rifeResults)
        if (result.seq == seq) return &result;
    return nullptr;
}

ID3D11ShaderResourceView* FrameGen::FullOf(ID3D11ShaderResourceView* srv) const
{
    if (!m_region || !srv) return srv;
    for (const Frame& f : m_frames)
        if (f.colorSrv.get() == srv) return f.fullSrv.get();
    return srv;
}

ID3D11ShaderResourceView* FrameGen::Render(double now, const FgOptions& options)
{
    m_outside = nullptr;
    ID3D11ShaderResourceView* result = RenderRegion(now, options);
    if (!m_region || !result) return result;
    // 게임 프레임을 그대로 보여 주는 경우에는 그 프레임의 전체 화면을 쓴다.
    if (ID3D11ShaderResourceView* full = FullOf(result); full != result) return full;
    // 만든 영역을 영역 밖 게임 프레임 위에 붙인다.
    const Frame* outside = m_outside ? m_outside : &m_frames[0];
    Cb cb = {};
    cb.srcSize[0] = (int)m_fullW;
    cb.srcSize[1] = (int)m_fullH;
    cb.gridSize[0] = (int)m_regionX;
    cb.gridSize[1] = (int)m_regionY;
    cb.lvlSize[0] = (int)m_w;
    cb.lvlSize[1] = (int)m_h;
    Run(m_csPaste.get(), { outside->fullSrv.get(), result }, m_regionOutput.uav.get(), cb, (m_fullW + 7) / 8, (m_fullH + 7) / 8);
    return m_regionOutput.srv.get();
}

ID3D11ShaderResourceView* FrameGen::RenderRegion(double now, const FgOptions& options)
{
    if (m_realtime) {
        ResolveIncoming(false);
        RifePoll(false);
        PollRifeEval();
        // 채점은 새 게임 프레임의 움직임 찾기와 같은 화면에 몰리지 않게, 받아들인 프레임이 없는 화면에 한 단계씩 돌린다.
        if (m_evalJob.active && !m_acceptedThisRender) RunEvaluationStep();
        m_acceptedThisRender = false;
    }
    PollReadbacks();
    PollCutChecks(false);
    TimerPoll(m_timerEstimate);
    m_stats.estimateMs = m_timerEstimate.ms;

    const bool wantRife = m_useRife;
    if (m_rife && wantRife) {
        RifeEngine::Result result;
        if (m_rife->TakeResult(result)) {
            if (m_realtime) {
                for (const auto& [seq, captured] : m_rifeTimes)
                    if (seq == result.seq) {
                        m_stats.rifeLagLastMs = (now - captured) * 1000.0;
                        m_rifeLagMedianMs = PushLag(m_rifeLags, now - captured, m_stats.rifeLagMs);
                    }
            }
            // 보관 중인 프레임 쌍의 결과만 쓴다. 더 늦은 결과는 이미 지나갔다.
            if (result.seq >= m_stats.realFrames - 1) RifeUpload(result);
            m_rife->Recycle(std::move(result.planes));
        }
        m_stats.rifeState = m_rife->GetState();
        m_stats.rifeMs = m_rife->AverageMs();
    } else {
        m_stats.rifeState = -1;
        m_stats.rifeMs = m_rife && RifeScoring(options) ? m_rife->AverageMs() : 0;  // 자동 방식이 블록 매칭을 쓰는 동안의 채점 시간
    }

    if (m_count == 0) return nullptr;
    const Frame& b = m_frames[0];
    m_held = b.colorSrv.get();
    m_stats.noRoom = false;
    m_stats.contentFrame = (double)b.seq;
    if (!m_pairValid || !m_liveFlow) {
        m_stats.displayT = 1;
        return b.colorSrv.get();
    }
    const Frame& a = m_frames[1];
    m_held = a.colorSrv.get();

    // 진짜 프레임이 주사율만큼 나오면 넣을 자리가 없으므로 그대로 보여 준다 (지연도 늘리지 않는다).
    const double vsync = 1.0 / std::max(options.refreshHz, 1.0);
    if (m_interval < vsync * 1.15 && !options.visualize) {
        m_stats.noRoom = true;
        m_stats.displayT = 1;
        m_held = b.colorSrv.get();
        return b.colorSrv.get();
    }

    // 표시 시계: 캡처 시각의 흔들림이 화면에 그대로 나타나지 않도록 천천히 따라간다.
    const bool extrapolate = options.method == FG_METHOD_EXTRAPOLATE;
    double delay = extrapolate ? -std::clamp(m_captureLead, 0.0, m_interval) : m_interval + kDisplayMargin;
    // RIFE 결과를 기다릴 시간만큼 화면을 더 늦춘다. 지연이 그만큼 늘어난다.
    // 결과가 프레임 간격 안에 나올 때만 늦춘다. 그보다 느리면 어차피 블록 매칭으로 보여 주므로 지연만 늘어난다.
    // 실시간에서는 캡처부터 결과가 나올 때까지 잰 시간을 쓴다 (GPU에서 입력을 읽어 오는 시간도 들어 있다).
    // 쓸지는 중앙값으로 정하고(가끔 튀는 값으로 켜졌다 꺼졌다 하면 표시 시계가 건너뛴다), 기다리는 시간은 프레임 간격의
    // 90%를 넘기지 않는다 (앞 쌍까지만 보관하므로). 그보다 늦은 결과는 그 쌍만 블록 매칭으로 대신한다.
    const double rifeTypical = m_realtime ? m_rifeLagMedianMs : m_stats.rifeMs;
    const double rifeWait = m_realtime ? std::min(m_stats.rifeLagMs, m_interval * 900.0) : m_stats.rifeMs;
    const bool rifeReady = wantRife && m_stats.rifeState == RifeEngine::STATE_READY && rifeTypical > 0 && rifeTypical < m_interval * 1000.0;
    if (rifeReady) delay += rifeWait / 1000.0;
    // 블록 매칭도 GPU가 바빠 프레임을 늦게 받아들이면 그만큼 늦춘다 (RIFE를 기다릴 때는 그 안에 들어 있다).
    else if (!extrapolate && m_realtime) delay += std::min(m_stats.acceptLagMs / 1000.0, m_interval);
    const double target = now - delay;
    m_clock += now - m_lastRender;
    m_lastRender = now;
    double error = target - m_clock;
    if (std::abs(error) > m_interval) m_clock = target;
    else m_clock += error * 0.1;

    // 게임 프레임 간격이 고르지 않으면 짧은 간격의 쌍이 도착했을 때 표시 시계가 아직 앞 쌍에 있다.
    // 이때 지금 쌍만 쓰면 시점이 0에 묶여 멈췄다가 건너뛰므로, 시계가 있는 쌍을 찾아 보여 준다.
    // RIFE는 표시 시계가 결과가 이미 나온 쌍을 지나고 있으면 새 결과가 나올 때까지 앞 쌍을 계속 보여 준다.
    const RifeFlow* rifeNew = rifeReady ? FindRife(m_stats.realFrames) : nullptr;
    const RifeFlow* rifeOld = rifeReady && m_tripleValid ? FindRife(m_stats.realFrames - 1) : nullptr;
    const bool olderUsable = !extrapolate && m_tripleValid && m_count >= 3 && (m_olderFlow || rifeOld);
    // 보간은 고르게 편 시각을 쓴다. 외삽은 표시 시계를 캡처 시각에 맞춰 두었으므로 캡처 시각을 그대로 쓴다.
    auto timeOf = [&](const Frame& f) { return extrapolate ? f.time : f.showTime; };
    const bool usePrevious = olderUsable && (m_clock < timeOf(a) || (rifeOld && !rifeNew));
    const Frame* showA = usePrevious ? &m_frames[2] : &a;
    const Frame* showB = usePrevious ? &m_frames[1] : &b;
    const RifeFlow* rife = usePrevious ? rifeOld : rifeNew;
    m_held = showA->colorSrv.get();

    float t = (float)((m_clock - timeOf(*showA)) / (timeOf(*showB) - timeOf(*showA)));
    if (extrapolate) t = std::clamp(t, 1.0f, (float)ExtrapolateLimit(showB->time - showA->time, m_interval));
    else t = std::clamp(t, 0.0f, 1.0f);
    if (options.multiplier >= 2) t = std::floor(t * options.multiplier) / options.multiplier;
    m_stats.displayT = t;
    m_stats.contentTime = timeOf(*showA) + (timeOf(*showB) - timeOf(*showA)) * t;  // 표시에 쓴 시간축 (고르게 편 시각)
    m_stats.contentFrame = (double)showA->seq + t;
    m_stats.captureContentTime = showA->time + (showB->time - showA->time) * t;
    // 영역 밖은 표시 시점에 가까운 게임 프레임을 보여 준다 (영역 안과 시간이 크게 어긋나지 않게).
    m_outside = extrapolate || t >= 0.5f ? showB : showA;

    // 장면 전환: 서로 다른 장면을 섞으면 두 장면이 겹친 이상한 화면이 되므로 가까운 게임 프레임을 그대로 보여 준다.
    if ((m_features & FG_FEATURE_CUT) && showB->seq == m_cutSeq && !options.visualize) {
        if (m_cutCounted != m_cutSeq) {
            m_cutCounted = m_cutSeq;
            m_stats.sceneCuts++;
        }
        const Frame* nearest = extrapolate || t >= 0.5f ? showB : showA;
        m_stats.displayT = nearest == showB ? 1 : 0;
        m_stats.contentFrame = (double)nearest->seq;
        m_stats.captureContentTime = nearest->time;
        return nearest->colorSrv.get();
    }

    if (options.visualize) {
        Project(*m_liveFlow, std::min(t, 1.0f));
        Cb cb = BaseCb(m_liveFlow);
        Run(m_csVisualize.get(), { nullptr, b.colorSrv.get(), m_liveFlow->motion.srv.get() }, m_output.uav.get(), cb, (m_w + 7) / 8,
            (m_h + 7) / 8);
        return m_output.srv.get();
    }

    if (!extrapolate && t <= 0.005f) return showA->colorSrv.get();
    if (t >= 0.995f && t <= 1.005f) return showB->colorSrv.get();

    TimerBegin(m_timerSynth);
    if (rife) {
        RifeCompose(*showA, *showB, *rife, t, m_output.uav.get());
        m_stats.rifeShown++;
    } else {
        // RIFE 결과가 없으면 블록 매칭으로 대신한다.
        if (wantRife) m_stats.rifeMissed++;
        const FgParams params = Effective(LearnedParams(options), options);
        if (usePrevious) {
            FlowSet olderSet = *m_olderFlow;
            olderSet.flow = olderSet.older;
            Synthesize(*showA, *showB, olderSet, t, params, m_output.uav.get());
        } else {
            Synthesize(a, b, *m_liveFlow, t, params, m_output.uav.get());
        }
    }
    TimerEnd(m_timerSynth);
    m_stats.synthMs = m_timerSynth.ms;
    return m_output.srv.get();
}

ID3D11ShaderResourceView* FrameGen::HeldFrame() const
{
    return FullOf(m_held);
}

// ---------------------------------------------------------------------------
// 슬로모션 테스트
// 실시간 제약 없이 표시 프레임을 전부 만들어 두므로, 느린 GPU에서도 목표 fps의 화면을 빠짐없이 볼 수 있다.
// 움직임 추정과 합성은 실시간 경로와 같은 셰이더를 쓴다. 표시 지연과 프레임 고르기는 이 방법으로 확인할 수 없다.
// ---------------------------------------------------------------------------

void FrameGen::SlowMoBegin(ID3D11Texture2D* source, UINT w, UINT h, int capacity)
{
    SlowMoClear();
    Reset();
    EnsureFrames(w, h);
    m_slowMoReal.reserve(capacity);
    for (int i = 0; i < capacity; i++) {
        m_slowMoReal.push_back(MakeTarget(w, h, DXGI_FORMAT_B8G8R8A8_UNORM, false));
        m_ctx->CopyResource(m_slowMoReal.back().tex.get(), source);
    }
    m_slowMoTimes.assign(capacity, 0.0);

    // 처음 쓰는 텍스처에 드라이버가 메모리를 잡느라 멈추는 일이 녹화 중에 생기지 않도록 여기서 끝날 때까지 기다린다.
    auto staging = GetStaging(w, h, DXGI_FORMAT_B8G8R8A8_UNORM);
    m_ctx->CopyResource(staging.get(), m_slowMoReal.back().tex.get());
    D3D11_MAPPED_SUBRESOURCE mapped;
    check_hresult(m_ctx->Map(staging.get(), 0, D3D11_MAP_READ, 0, &mapped));
    m_ctx->Unmap(staging.get(), 0);
    RecycleStaging(staging);
    m_rifeHeightLimit = 10000;  // 시간 제한이 없으므로 실시간에서 낮춘 입력 높이를 되돌린다
}

bool FrameGen::SlowMoRecord(ID3D11Texture2D* source, UINT w, UINT h, double time)
{
    if (w != m_w || h != m_h) return false;
    if (SlowMoFull()) return true;

    Frame& incoming = m_frames[kFrames - 1];
    m_ctx->CopyResource(incoming.color.get(), source);
    BuildPyramid(incoming);
    if (m_count > 0 && IsDuplicate(incoming, m_frames[0])) {
        m_stats.duplicates++;
        return true;
    }
    std::rotate(m_frames.begin(), m_frames.end() - 1, m_frames.end());
    m_count = std::min(m_count + 1, kFrames - 1);

    if (m_slowMoFirstSeen < 0) m_slowMoFirstSeen = time;
    if (time - m_slowMoFirstSeen < kSlowMoWarmup) return true;

    m_ctx->CopyResource(m_slowMoReal[m_slowMoRecorded].tex.get(), source);
    m_slowMoTimes[m_slowMoRecorded] = time;
    m_slowMoRecorded++;
    return true;
}

double FrameGen::SlowMoSpan() const
{
    return m_slowMoRecorded >= 2 ? m_slowMoTimes[m_slowMoRecorded - 1] - m_slowMoTimes[0] : 0;
}

bool FrameGen::SlowMoStartGenerating(int targetFps, int maxFrames)
{
    if (m_slowMoRecorded < 2) return false;
    m_slowMoReal.resize(m_slowMoRecorded);
    m_slowMoCounts.assign(m_slowMoRecorded - 1, 0);

    // 반올림 오차가 쌓이지 않도록 첫 프레임부터의 시간으로 정한다.
    int emitted = 0;
    for (int i = 0; i + 1 < m_slowMoRecorded; i++) {
        const int end = std::min(maxFrames, (int)std::lround((m_slowMoTimes[i + 1] - m_slowMoTimes[0]) * targetFps));
        m_slowMoCounts[i] = std::max(0, end - emitted);
        emitted = std::max(emitted, end);
    }
    m_slowMoTotal = emitted;
    m_slowMoNext = 0;

    std::vector<double> gaps;
    for (int i = 0; i + 1 < m_slowMoRecorded; i++) gaps.push_back(m_slowMoTimes[i + 1] - m_slowMoTimes[i]);
    std::nth_element(gaps.begin(), gaps.begin() + gaps.size() / 2, gaps.end());
    m_slowMoTypical = gaps[gaps.size() / 2];
    m_slowMoFrames.reserve(emitted);
    ClearStill();  // 고정 픽셀 기록은 녹화한 프레임 쌍으로 처음부터 다시 쌓는다
    return emitted > 0;
}

bool FrameGen::SlowMoGenerateStep(const FgOptions& options)
{
    if (m_slowMoNext >= (int)m_slowMoCounts.size()) return true;

    // 슬로모션도 자동 방식이면 이 게임에서 고른 쪽으로 만든다.
    bool useRife = options.generator == FG_GENERATOR_RIFE ||
                   (options.generator == FG_GENERATOR_AUTO && m_profile && m_profile->rife.prefer && RifeEngine::FilesExist(RifeEngine::DefaultDirectory()));
    m_slowMoRifeLoading = false;
    if (useRife) {
        const bool sizeReady = EnsureRife(options.quality, false);
        const RifeEngine::State state = m_rife->GetState();
        if (state == RifeEngine::STATE_LOADING || (state == RifeEngine::STATE_READY && !sizeReady)) {
            m_slowMoRifeLoading = true;
            return false;
        }
        useRife = state == RifeEngine::STATE_READY;
    }

    const int index = m_slowMoNext++;
    const int count = m_slowMoCounts[index];
    if (count == 0) return m_slowMoNext >= (int)m_slowMoCounts.size();

    const Target& first = m_slowMoReal[index];
    const Target& second = m_slowMoReal[index + 1];
    const double gap = m_slowMoTimes[index + 1] - m_slowMoTimes[index];

    SlowMoFrame shown;
    shown.srv = shown.held = first.srv.get();
    shown.real = index;
    m_slowMoFrames.push_back(shown);

    // 외삽은 실시간과 같이 다음 진짜 프레임을 쓰지 않고, 바로 앞 두 장의 움직임을 이어서 예측한다.
    const bool extrapolate = options.method == FG_METHOD_EXTRAPOLATE;
    const double prevGap = index > 0 ? m_slowMoTimes[index] - m_slowMoTimes[index - 1] : 0;
    if (count > 1 && (gap >= kPauseGap || (extrapolate && (index == 0 || prevGap >= kPauseGap)))) {
        // 게임이 멈췄던 구간은 보간하지 않고 진짜 프레임을 그대로 둔다. 외삽할 앞 프레임이 없을 때도 같다.
        for (int j = 1; j < count; j++) m_slowMoFrames.push_back(shown);
    } else if (count > 1 && extrapolate) {
        Frame& a = m_frames[1];
        Frame& b = m_frames[0];
        m_ctx->CopyResource(a.color.get(), m_slowMoReal[index - 1].tex.get());
        m_ctx->CopyResource(b.color.get(), first.tex.get());
        BuildPyramid(a);
        BuildPyramid(b);
        FgParams params = Effective(LearnedParams(options), options);
        const bool longGap = IsLongGap(prevGap, m_slowMoTypical);
        if (longGap) params = ForLongGap(params);
        FlowSet& set = GetFlowSet(params.cellPx);
        UpdateMapTexture();
        const bool useMap = options.useMap && params.useMap && m_profile && m_profile->mapSamples >= 20;
        Estimate(a, b, params, set, !longGap, useMap, prevGap);
        for (int j = 1; j < count; j++) {
            m_slowMoGenerated.push_back(MakeTarget(m_w, m_h, DXGI_FORMAT_R8G8B8A8_UNORM, true));
            const Target& out = m_slowMoGenerated.back();
            shown.srv = out.srv.get();
            shown.t = (float)std::min(1.0 + gap * j / count / prevGap, ExtrapolateLimit(prevGap, m_slowMoTypical));
            shown.generated = true;
            Synthesize(a, b, set, shown.t, params, out.uav.get());
            m_slowMoFrames.push_back(shown);
        }
    } else if (count > 1) {
        Frame& a = m_frames[1];
        Frame& b = m_frames[0];
        m_ctx->CopyResource(a.color.get(), first.tex.get());
        m_ctx->CopyResource(b.color.get(), second.tex.get());
        BuildPyramid(a);
        BuildPyramid(b);

        if (useRife) {
            RifeEngine::Result result;
            useRife = m_rife->RunBlocking(RifePrepare(a), RifePrepare(b), (int)m_rifeW, (int)m_rifeH, result);
            if (useRife) {
                RifeUpload(result);
                m_slowMoRifeHeight = (int)m_rifeH;
            }
        }
        FgParams params = Effective(LearnedParams(options), options);
        const bool longGap = IsLongGap(gap, m_slowMoTypical);
        if (longGap) params = ForLongGap(params);
        FlowSet& set = GetFlowSet(params.cellPx);
        bool cut = false;
        if (!useRife || (m_features & FG_FEATURE_CUT)) {
            UpdateMapTexture();
            const bool useMap = options.useMap && params.useMap && m_profile && m_profile->mapSamples >= 20;
            Estimate(a, b, params, set, !longGap, useMap, gap);
            if (!useRife && (m_features & FG_FEATURE_STILL)) UpdateStill(a, b, set);
            // 장면 전환이면 실시간과 같이 가까운 진짜 프레임을 보여 준다 (RIFE도 움직임 찾기로 판단한다).
            if (m_features & FG_FEATURE_CUT) cut = CutScore(a, b, set) > kCutLowShare;
        }
        for (int j = 1; j < count; j++) {
            m_slowMoGenerated.push_back(MakeTarget(m_w, m_h, DXGI_FORMAT_R8G8B8A8_UNORM, true));
            const Target& out = m_slowMoGenerated.back();
            shown.srv = out.srv.get();
            shown.t = (float)j / count;
            shown.generated = true;
            if (cut) Blend(a, b, shown.t < 0.5f ? 0.0f : 1.0f, out.uav.get());
            else if (useRife) RifeCompose(a, b, m_rifeResults[0], shown.t, out.uav.get());
            else Synthesize(a, b, set, shown.t, params, out.uav.get());
            m_slowMoFrames.push_back(shown);
        }
    }
    return m_slowMoNext >= (int)m_slowMoCounts.size();
}

std::vector<uint32_t> FrameGen::SlowMoReadFrame(int index)
{
    const SlowMoFrame& frame = m_slowMoFrames[index];
    com_ptr<ID3D11Resource> resource;
    frame.srv->GetResource(resource.put());
    auto tex = resource.as<ID3D11Texture2D>();
    D3D11_TEXTURE2D_DESC td;
    tex->GetDesc(&td);
    auto staging = GetStaging(td.Width, td.Height, td.Format);
    m_ctx->CopyResource(staging.get(), tex.get());
    D3D11_MAPPED_SUBRESOURCE mapped;
    check_hresult(m_ctx->Map(staging.get(), 0, D3D11_MAP_READ, 0, &mapped));
    std::vector<uint32_t> out((size_t)td.Width * td.Height);
    for (UINT y = 0; y < td.Height; y++)
        memcpy(&out[(size_t)y * td.Width], static_cast<const char*>(mapped.pData) + (size_t)y * mapped.RowPitch, td.Width * 4);
    m_ctx->Unmap(staging.get(), 0);
    RecycleStaging(staging);
    if (td.Format == DXGI_FORMAT_B8G8R8A8_UNORM)
        for (uint32_t& c : out) c = (c & 0xFF00FF00) | ((c & 0xFF) << 16) | ((c >> 16) & 0xFF);
    return out;
}

void FrameGen::SlowMoClear()
{
    ClearStill();
    m_slowMoFrames.clear();
    m_slowMoGenerated.clear();
    m_slowMoReal.clear();
    m_slowMoTimes.clear();
    m_slowMoCounts.clear();
    m_slowMoRecorded = m_slowMoNext = m_slowMoTotal = m_slowMoRifeHeight = 0;
    m_slowMoFirstSeen = -1;
    m_slowMoRifeLoading = false;
}

// ---------------------------------------------------------------------------
// 자체 테스트용
// ---------------------------------------------------------------------------

void FrameGen::TestLoadFrame(int slot, const uint32_t* rgba, UINT w, UINT h)
{
    EnsureFrames(w, h);
    Frame& f = m_frames[slot];
    // 프레임 텍스처는 BGRA다.
    std::vector<uint32_t> bgra((size_t)w * h);
    for (size_t i = 0; i < bgra.size(); i++) {
        uint32_t c = rgba[i];
        bgra[i] = (c & 0xFF00FF00) | ((c & 0xFF) << 16) | ((c >> 16) & 0xFF);
    }
    m_ctx->UpdateSubresource(f.color.get(), 0, nullptr, bgra.data(), w * 4, 0);
    BuildPyramid(f);
}

float FrameGen::BlockingMsePsnr(ID3D11ShaderResourceView* x, ID3D11ShaderResourceView* y)
{
    D3D11_TEXTURE2D_DESC td;
    m_mse.tex->GetDesc(&td);
    Cb cb = BaseCb(nullptr);
    cb.gridSize[0] = (int)td.Width;
    cb.gridSize[1] = (int)td.Height;
    Run(m_csMse.get(), { x, y }, m_mse.uav.get(), cb, (td.Width + 3) / 4, (td.Height + 3) / 4);
    auto staging = GetStaging(td.Width, td.Height, td.Format);
    m_ctx->CopyResource(staging.get(), m_mse.tex.get());
    float mse = MseFromStaging(staging.get(), td.Width, td.Height);
    RecycleStaging(staging);
    return PsnrFromMse(mse);
}

float FrameGen::TestBlendPsnr(int a, int b, int reference, float t)
{
    Blend(m_frames[a], m_frames[b], t, m_evalOutput.uav.get());
    return BlockingMsePsnr(m_evalOutput.srv.get(), m_frames[reference].colorSrv.get());
}

float FrameGen::TestHoldPsnr(int a, int reference)
{
    return BlockingMsePsnr(m_frames[a].colorSrv.get(), m_frames[reference].colorSrv.get());
}

FrameGen::TestResult FrameGen::TestSynthPsnr(int a, int b, int reference, float t, const FgParams& params, bool useMap, double interval)
{
    TestResult result;
    FlowSet& set = GetFlowSet(params.cellPx);

    TimerBegin(m_timerEstimate);
    Estimate(m_frames[a], m_frames[b], params, set, false, useMap || params.useMap, interval);
    TimerEnd(m_timerEstimate);

    TimerBegin(m_timerSynth);
    Synthesize(m_frames[a], m_frames[b], set, t, params, m_evalOutput.uav.get());
    TimerEnd(m_timerSynth);

    result.psnr = BlockingMsePsnr(m_evalOutput.srv.get(), m_frames[reference].colorSrv.get());
    m_ctx->Flush();
    for (int tries = 0; tries < 50; tries++) {
        TimerPoll(m_timerEstimate);
        TimerPoll(m_timerSynth);
        bool waiting = false;
        for (auto& s : m_timerEstimate.slots) waiting |= s.pending;
        for (auto& s : m_timerSynth.slots) waiting |= s.pending;
        if (!waiting) break;
        Sleep(1);
    }
    result.estimateMs = (float)m_timerEstimate.ms;
    result.synthMs = (float)m_timerSynth.ms;
    m_liveFlow = &set;
    return result;
}

std::vector<uint32_t> FrameGen::TestReadOutput()
{
    D3D11_TEXTURE2D_DESC td;
    m_evalOutput.tex->GetDesc(&td);
    auto staging = GetStaging(td.Width, td.Height, td.Format);
    m_ctx->CopyResource(staging.get(), m_evalOutput.tex.get());
    D3D11_MAPPED_SUBRESOURCE mapped;
    check_hresult(m_ctx->Map(staging.get(), 0, D3D11_MAP_READ, 0, &mapped));
    std::vector<uint32_t> out((size_t)td.Width * td.Height);
    for (UINT y = 0; y < td.Height; y++)
        memcpy(&out[(size_t)y * td.Width], static_cast<const char*>(mapped.pData) + (size_t)y * mapped.RowPitch, td.Width * 4);
    m_ctx->Unmap(staging.get(), 0);
    RecycleStaging(staging);
    return out;
}

std::vector<uint32_t> FrameGen::TestReadSrv(ID3D11ShaderResourceView* srv, UINT& w, UINT& h)
{
    com_ptr<ID3D11Resource> resource;
    srv->GetResource(resource.put());
    auto tex = resource.as<ID3D11Texture2D>();
    D3D11_TEXTURE2D_DESC td;
    tex->GetDesc(&td);
    w = td.Width;
    h = td.Height;
    auto staging = GetStaging(td.Width, td.Height, td.Format);
    m_ctx->CopyResource(staging.get(), tex.get());
    D3D11_MAPPED_SUBRESOURCE mapped;
    check_hresult(m_ctx->Map(staging.get(), 0, D3D11_MAP_READ, 0, &mapped));
    std::vector<uint32_t> out((size_t)td.Width * td.Height);
    for (UINT y = 0; y < td.Height; y++)
        memcpy(&out[(size_t)y * td.Width], static_cast<const char*>(mapped.pData) + (size_t)y * mapped.RowPitch, td.Width * 4);
    m_ctx->Unmap(staging.get(), 0);
    RecycleStaging(staging);
    if (td.Format == DXGI_FORMAT_B8G8R8A8_UNORM)
        for (uint32_t& c : out) c = (c & 0xFF00FF00) | ((c & 0xFF) << 16) | ((c >> 16) & 0xFF);
    return out;
}

std::vector<uint32_t> FrameGen::TestReadVisualize(int a, int b, const FgParams& params, float t)
{
    FlowSet& set = GetFlowSet(params.cellPx);
    Project(set, t);
    Cb cb = BaseCb(&set);
    Run(m_csVisualize.get(), { nullptr, m_frames[b].colorSrv.get(), set.motion.srv.get() }, m_evalOutput.uav.get(), cb, (m_w + 7) / 8,
        (m_h + 7) / 8);
    (void)a;
    return TestReadOutput();
}

void FrameGen::TestAddFlowSample(const FgParams& params, double interval)
{
    if (!m_profile) return;
    FlowSet& set = GetFlowSet(params.cellPx);
    auto staging = GetStaging(set.gridW, set.gridH, DXGI_FORMAT_R32G32B32A32_FLOAT);
    m_ctx->CopyResource(staging.get(), set.flow[0].tex.get());
    D3D11_MAPPED_SUBRESOURCE mapped;
    check_hresult(m_ctx->Map(staging.get(), 0, D3D11_MAP_READ, 0, &mapped));
    m_profile->AddFlowSample(static_cast<const float*>(mapped.pData), (int)set.gridW, (int)set.gridH,
                             (int)(mapped.RowPitch / sizeof(float)), interval);
    m_ctx->Unmap(staging.get(), 0);
    RecycleStaging(staging);
}

void FrameGen::TestUpdateMapTexture()
{
    UpdateMapTexture();
}

bool FrameGen::TestRifeRun(int a, int b, int quality)
{
    while (!EnsureRife(quality, false) && m_rife->GetState() != RifeEngine::STATE_FAILED) Sleep(10);
    if (m_rife->GetState() != RifeEngine::STATE_READY) return false;

    RifeEngine::Result result;
    if (!m_rife->RunBlocking(RifePrepare(m_frames[a]), RifePrepare(m_frames[b]), (int)m_rifeW, (int)m_rifeH, result)) return false;
    RifeUpload(result);
    m_rife->Recycle(std::move(result.planes));
    m_rifeLastInferMs = (float)result.ms;
    return true;
}

FrameGen::RifeTestResult FrameGen::TestRifePsnr(int a, int b, int reference, float t)
{
    RifeTestResult r;
    RifeCompose(m_frames[a], m_frames[b], m_rifeResults[0], t, m_evalOutput.uav.get());
    r.psnr = BlockingMsePsnr(m_evalOutput.srv.get(), m_frames[reference].colorSrv.get());
    r.inferMs = m_rifeLastInferMs;
    return r;
}

void FrameGen::TestUpdateStill(int a, int b)
{
    const FgParams params;
    FlowSet& set = GetFlowSet(params.cellPx);
    Estimate(m_frames[a], m_frames[b], params, set, false, false, 1.0 / 30.0);
    UpdateStill(m_frames[a], m_frames[b], set);
}

float FrameGen::TestCutScore(int a, int b, const FgParams& params)
{
    FlowSet& set = GetFlowSet(params.cellPx);
    Estimate(m_frames[a], m_frames[b], params, set, false, false, 1.0 / 30.0);
    return CutScore(m_frames[a], m_frames[b], set);
}

std::array<float, 4> FrameGen::TestCutStats(int a, int b, const FgParams& params, double interval)
{
    FlowSet& set = GetFlowSet(params.cellPx);
    Estimate(m_frames[a], m_frames[b], params, set, false, false, interval);
    RunCutStats(m_frames[a], m_frames[b], set);
    auto staging = GetStaging(1, 1, DXGI_FORMAT_R32G32B32A32_FLOAT);
    m_ctx->CopyResource(staging.get(), m_cutStats.tex.get());
    D3D11_MAPPED_SUBRESOURCE mapped;
    check_hresult(m_ctx->Map(staging.get(), 0, D3D11_MAP_READ, 0, &mapped));
    const float* v = static_cast<const float*>(mapped.pData);
    const std::array<float, 4> out = { v[0], v[1], v[2], v[3] };
    m_ctx->Unmap(staging.get(), 0);
    RecycleStaging(staging);
    return out;
}

std::string FrameGen::TestRifeError()
{
    return m_rife ? m_rife->GetError() : std::string();
}
