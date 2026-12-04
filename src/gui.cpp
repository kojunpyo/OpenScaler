// OpenScaler 설정 창
//
// Dear ImGui로 대상 창 선택, 시작/중지, 업스케일 설정, 상태를 한 화면에 보여 준다.
// 디자인: 흰 바탕 + 하늘색 픽셀 스타일 (두꺼운 테두리, 각진 모서리, 픽셀 글꼴 Neo둥근모 Pro).
// 픽셀 글꼴은 16px 기준이다. 사용자 요청으로 본문은 14px x P, 덜 중요한 글은 12px x P로 조금 작게 그린다.
// P는 Windows 배율에 비례한다 (100%에서 4/3). 창 크기는 사용자가 정한 대로 100%에서 GitHub Desktop 창(약 960 x 660)쯤이다.
// 캡처/렌더링과 같은 D3D11 디바이스를 쓰고, 메인 루프(main.cpp)에서 매 반복마다 GuiRender를 부른다.

#include "gui.h"
#include "app.h"
#include "game_profile.h"
#include "rife.h"
#include "resource.h"

#include <commdlg.h>
#include <dwmapi.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <string>
#include <vector>

#include "imgui.h"
#include "imgui_impl_dx11.h"
#include "imgui_impl_win32.h"

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

using Microsoft::WRL::ComPtr;
using Clock = std::chrono::steady_clock;

namespace {

ID3D11Device* g_device = nullptr;
ID3D11DeviceContext* g_ctx = nullptr;
HWND g_hwnd = nullptr;
ComPtr<IDXGISwapChain1> g_swapChain;
ComPtr<ID3D11RenderTargetView> g_rtv;
bool g_open = false;
bool g_minimized = false;
float g_dpiScale = 1.0f;   // Windows 배율 (125% = 1.25)
float g_pendingDpi = 0;    // 배율이 다른 모니터로 옮겨지면 다음 프레임에 글꼴과 크기를 다시 만든다
float P = 2.0f;            // 픽셀 하나의 크기 (본문 글꼴 14px x P). 배율에 비례하는 실수
Clock::time_point g_lastRender;

ImFont* g_fontBody = nullptr;   // 본문, 옵션 이름, 버튼 (Neo둥근모 Pro 14px x P)
ImFont* g_fontTitle = nullptr;  // 제목 (28px x P)
ImFont* g_fontThin = nullptr;   // 덜 중요한 글: 설명, 상태, (?)와 도움말 (12px x P)
ComPtr<ID3D11ShaderResourceView> g_logo;
int g_logoSize = 0;

// 확대 화면 위 메뉴: 설정 창과 따로 ImGui 컨텍스트를 하나 더 두고, 글꼴 아틀라스는 함께 쓴다 (글꼴 포인터를 그대로 쓰려고).
ImFontAtlas* g_atlas = nullptr;
ImGuiContext* g_mainCtx = nullptr;
ImGuiContext* g_overlayCtx = nullptr;
bool g_overlayFontsDirty = false;  // 설정 창의 배율이 바뀌어 글꼴을 다시 만들었으면 메뉴 쪽 텍스처와 스타일도 다시 만든다
bool g_inOverlay = false;          // 지금 확대 화면 위 메뉴를 그리는 중
bool g_overlayScrollTop = true;    // 메뉴를 열면 맨 위부터 보여 준다
Clock::time_point g_overlayLast;

ImFontAtlas* SharedAtlas()
{
    if (!g_atlas) g_atlas = IM_NEW(ImFontAtlas)();
    return g_atlas;
}

// 색상: 흰 바탕 + 하늘색
ImVec4 Rgb(int hex, float a = 1.0f)
{
    return ImVec4(((hex >> 16) & 0xFF) / 255.0f, ((hex >> 8) & 0xFF) / 255.0f, (hex & 0xFF) / 255.0f, a);
}
const ImVec4 kWhite = Rgb(0xFFFFFF);
// 사용자가 정한 두 색: 연한 하늘색 #A6DAF4(구역 테두리), 진한 하늘색 #00AFF0(중요한 글, 주요 버튼).
// 나머지는 이 두 색에서 만든 단계다 (흰 바탕에서 읽히도록 본문과 설명은 조금 어둡게).
const ImVec4 kSky = Rgb(0xA6DAF4);       // 연한 하늘색: 구역과 입력 칸 테두리
const ImVec4 kSkyDeep = Rgb(0x00AFF0);   // 진한 하늘색: 제목, 중요한 글, 주요 버튼 (로고의 사선과 같은 색)
const ImVec4 kSkyHover = Rgb(0xEAF6FD);  // 마우스를 올렸을 때 채우는 색
const ImVec4 kSkyMid = Rgb(0xD0ECFA);    // 누르고 있을 때 / 선택된 항목
const ImVec4 kSkyText = Rgb(0x3592BE);   // 옵션 이름
const ImVec4 kSkySoft = Rgb(0x68AACB);   // 설명 글, 상태
const ImVec4 kSkyPress = Rgb(0x0093CC);  // 진한 버튼을 누르고 있을 때
const ImVec4 kSkyLift = Rgb(0x3CC3F5);   // 진한 버튼에 마우스를 올렸을 때

// 구역 색 묶음. 모든 구역을 연한 하늘색 테두리로 잡고, 중요한 글만 진한 하늘색으로 쓴다.
struct Palette {
    ImVec4 border;  // 상자와 입력 칸 테두리
    ImVec4 title;   // "* 구역 제목" (가장 진하게)
    ImVec4 text;    // 옵션 이름
    ImVec4 soft;    // 설명 글 (가장 연하게)
    ImVec4 hover;   // 마우스를 올렸을 때 채우는 색
    ImVec4 active;  // 누르고 있을 때 / 선택된 항목
    ImVec4 fill;    // 체크 표시, 슬라이더 손잡이
    ImVec4 fillActive;
};
const Palette kSkyPalette = { kSky, kSkyDeep, kSkyText, kSkySoft, kSkyHover, kSkyMid, kSky, kSkyDeep };
// 대상 창(시작하는 곳): 진한 하늘색 테두리에 옅은 하늘색 바탕. 바탕과 겹치지 않게 마우스를 올린 색은 한 단계 진하게.
const Palette kTargetPalette = { kSkyDeep, kSkyDeep, kSkyText, kSkySoft, kSkyMid, kSkyMid, kSky, kSkyDeep };
const Palette* g_pal = &kSkyPalette;

// 지금부터 그리는 위젯에 색 묶음을 적용한다 (PopPalette로 되돌린다)
void PushPalette(const Palette& p)
{
    g_pal = &p;
    ImGui::PushStyleColor(ImGuiCol_Border, p.border);
    ImGui::PushStyleColor(ImGuiCol_Text, p.text);
    ImGui::PushStyleColor(ImGuiCol_TextDisabled, p.soft);
    ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, p.hover);
    ImGui::PushStyleColor(ImGuiCol_FrameBgActive, p.hover);
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, p.hover);
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, p.active);
    ImGui::PushStyleColor(ImGuiCol_Header, p.active);
    ImGui::PushStyleColor(ImGuiCol_HeaderHovered, p.hover);
    ImGui::PushStyleColor(ImGuiCol_HeaderActive, p.active);
    ImGui::PushStyleColor(ImGuiCol_SliderGrab, p.fill);
    ImGui::PushStyleColor(ImGuiCol_SliderGrabActive, p.fillActive);
    ImGui::PushStyleColor(ImGuiCol_CheckMark, p.fill);
    ImGui::PushStyleColor(ImGuiCol_TableRowBgAlt, p.hover);
}

void PopPalette()
{
    ImGui::PopStyleColor(14);
    g_pal = &kSkyPalette;
}

const char* kModeDescriptions[MODE_COUNT] = {
    "픽셀을 그대로 키웁니다. 픽셀 아트용.",
    "부드럽지만 흐립니다. 그냥 늘린 화면과 같아요.",
    "3차 곡선 보간. Bilinear보다 선명합니다.",
    "선명한 sinc 보간 + 테두리 번짐 억제.",
    "AMD FSR 1.0. 윤곽선이 가장 깔끔해요. (추천)",
};

// 설명 글 (연한 색으로 표시). 기능 설명은 대부분 (?) 도움말로 옮겼다.
const char* kSubtitle = "v" OPENSCALER_VERSION "  ·  창 모드 게임 업스케일러 · 프레임 생성";
const char* kSharpnessDesc = "확대로 흐려진 윤곽선을 또렷하게 해요. 너무 높으면 테두리가 하얗게 번져요.";
const char* kIntegerDesc = "2배, 3배처럼 정수 배율로만 키워 픽셀이 고르게 커져요. 픽셀 아트용, 가장자리에 여백이 생길 수 있어요.";
const char* kFpsFormat = "출력 %.0f fps · 캡처 %.0f fps";
const char* kHotkeyBusyFormat = "다른 프로그램이 쓰는 단축키: %s";
const char* kModeRifeDesc = "RIFE: 신경망으로 게임 프레임 사이의 움직임을 찾아 중간 프레임을 넣어요. 빠른 움직임에 강하지만 GPU를 더 쓰고, 화면이 한 프레임과 계산 시간만큼 늦어져요. 게임별 학습은 신경망 입력 크기만 맞춰요.";
const char* kLearnRifeFormat = "RIFE: 채점 %d회 · 블록 매칭보다 %+.1f dB · 입력 %s";
const char* kModeBlockDesc = "블록 매칭: 화면을 작은 칸으로 나눠 움직임을 찾아 중간 프레임을 넣어요. 게임별 학습으로 게임마다 값이 맞춰져요. 화면이 한 프레임 늦어져요.";
const char* kModeExtrapolateDesc = "외삽: 지금까지의 움직임으로 다음 게임 프레임이 오기 전 장면을 미리 만들어요. 늦어지지 않지만 덜 정확해요.";
const char* kFgStatusFormat = "게임 %.0f fps · 움직임 찾기 %.1f ms · 합성 %.1f ms";
const char* kFgNoRoomFormat = "게임이 %.0f fps라 넣을 자리가 없어요";
const char* kFgRifeFormat = "게임 %.0f fps · 신경망 %.0f ms · 합성 %.1f ms";
const char* kRifeLoading = "RIFE 준비 중이에요. 그동안은 블록 매칭을 써요.";
const char* kRifeFailed = "RIFE를 쓸 수 없어 블록 매칭을 써요. 실행 파일 옆 rife 폴더를 확인하세요.";
const char* kRifeMissing = "실행 파일 옆에 rife 폴더가 없어 블록 매칭을 써요.";
const char* kRifeTooSlow = "RIFE가 이 PC에서 제때 끝나지 않아 블록 매칭을 써요. 확대를 다시 시작하면 다시 시도해요.";
const char* kLearnDesc = "게임 프레임을 가리고 다시 만들어 채점하며 게임마다 값을 맞춰요. 보간과 외삽은 따로 배워요. 화면은 저장하지 않아요.";
const char* kLearnInterpFormat = "보간: 채점 %d회 · 기본값과 다른 설정 %d개";
const char* kLearnExtrapFormat = "외삽: 채점 %d회 · 기본값과 다른 설정 %d개";
const char* kGraphLegend = "진한 선: 프레임 생성 · 연한 선: 단순 섞기";
const char* kGraphLegendExtrap = "진한 선: 외삽 · 연한 선: 앞 프레임 그대로";
const char* kNoProfiles = "아직 기록이 없어요. 프레임 생성을 켜고 게임을 확대하면 생겨요.";
const char* kNoHistory = "채점이 40번 쌓이면 그래프가 나와요";
const char* kSlowMoDesc = "짧게 녹화해 프레임을 채운 뒤 느리게 틀어요. 고주사율 모니터가 없어도 그 모니터에서 보일 장면을 모두 볼 수 있어요. 프레임 생성이 꺼져 있어도 돼요.";
const char* kSlowMoIdle = "확대를 시작하면 쓸 수 있어요";
const char* kSlowMoPlan = "%d초 녹화 > %d장 > %.1f초 동안 재생";
const char* kSlowMoWaiting = "곧 녹화해요. 게임 창을 눌러 주세요";
const char* kSlowMoRecording = "녹화 중이에요";
const char* kSlowMoGenerating = "프레임 만드는 중 %d / %d";
const char* kSlowMoPlaying = "재생 중 %d / %d";
const char* kRegionDesc = "리듬게임의 건반처럼 움직이는 곳만 고르면 계산이 줄고, 학습도 그 안에서만 해요. 영역 밖은 게임 화면을 그대로 보여 줘요.";
const char* kRegionIdle = "확대를 시작하면 지정할 수 있어요";
const char* kRegionNone = "지정한 영역 없음 · 화면 전체에 만들어요";
const char* kRegionFormat = "지정한 영역: 가로 %d%% · 세로 %d%% (원본 %d×%d)";
const char* kRegionEditing = "확대 화면에서 테두리를 끌어 조절하고 Enter로 저장해요";
const char* kRegionAdviceNoFg = "프레임 생성을 켜고 게임을 10초쯤 한 뒤 눌러 주세요";
const char* kRegionAdviceNotEnough = "움직임을 모으는 중이에요. 게임을 몇 초 더 한 뒤 눌러 주세요";
const char* kRegionAdviceStill = "화면이 거의 움직이지 않았어요. 플레이 중에 눌러 주세요";
const char* kRegionAdviceEverywhere = "화면 대부분이 움직여서 좁힐 곳이 없어요";
const char* kRegionRecommendHelp = "최근 10초 동안 자주 바뀐 곳을 감싸 영역 편집 창에 그려 줘요. 테두리를 다듬고 Enter로 저장하면 돼요.";
const char* g_regionAdvice = nullptr;  // 영역 추천을 하지 못한 까닭
const char* kOverlayHint = "Alt+Shift+M으로 열고 닫아요. 메뉴가 열려 있는 동안에는 마우스로 메뉴만 누를 수 있고, 게임 키보드 입력은 그대로예요.";
const char* kOverlayShareNote = "학습 데이터 내보내기와 가져오기는 설정 창에서 할 수 있어요.";
const char* kOverlayCaptureNote = "1인칭 게임처럼 커서를 붙잡아 두는 게임은 게임 메뉴(Esc)를 먼저 열어야 메뉴를 누를 수 있어요.";
// 확대를 시작하면 묻는 팝업 (문구는 사용자가 정함)
const char* kAskRegionTitle = "프레임 생성 영역을 지정할까요?";
const char* kAskRegionDesc = "(리듬게임 등 특정 영역만이 필요한 게임의 성능이 개선됩니다. 언제든 영역을 다시 지정할 수 있습니다.)";
const char* kComputingTitle = "추천 영역 계산 중...";
const char* kComputingFormat = "게임을 계속하면 자주 움직이는 곳을 찾아요 (%.0f / %.0f초) · Alt+Shift+M: 취소";
const char* kComputingStill = "화면이 거의 움직이지 않아요. 게임을 플레이해 주세요 · Alt+Shift+M: 취소";
const char* kMenuHint = "Alt+Shift+M을 누르면 메뉴를 다시 열 수 있어요";
const char* kEverywhereTitle = "좁힐 곳을 찾지 못했어요";
const char* kEverywhereDesc = "화면 대부분이 움직여서 영역을 줄여도 이득이 없어요. 필요하면 직접 지정할 수 있어요.";
const char* kLearnGainFormat = "%s 최근 채점 %d회 평균, 기준보다 %+.1f dB";
const char* kShareNotYet = "채점이 200회 넘게 쌓이면 공유하기 좋아요";
const char* kShareDesc = "잘 학습된 데이터를 파일로 주고받을 수 있어요. 방법은 저장소의 docs/sharing-profiles.md에 있어요.";

const char* kHotkeys[][2] = {
    { "Alt+Shift+S", "확대 시작/중지" },
    { "Alt+Shift+M", "확대 화면 위 메뉴" },
    { "Alt+Shift+F", "프레임 생성" },
    { "Alt+Shift+Q", "종료" },
};

// ---------------------------------------------------------------------------
// 대상 창 목록
// ---------------------------------------------------------------------------

struct WindowEntry {
    HWND hwnd;
    std::string label;
};
std::vector<WindowEntry> g_windows;
HWND g_selected = nullptr;

std::string ToUtf8(const std::wstring& s)
{
    if (s.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0, nullptr, nullptr);
    std::string out(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, s.c_str(), (int)s.size(), out.data(), n, nullptr, nullptr);
    return out;
}

std::wstring ProcessName(HWND hwnd)
{
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!proc) return {};
    wchar_t path[MAX_PATH];
    DWORD len = MAX_PATH;
    std::wstring name;
    if (QueryFullProcessImageNameW(proc, 0, path, &len)) {
        name.assign(path, len);
        size_t slash = name.find_last_of(L"\\/");
        if (slash != std::wstring::npos) name = name.substr(slash + 1);
    }
    CloseHandle(proc);
    return name;
}

std::string WindowLabel(HWND hwnd)
{
    wchar_t title[256] = {};
    GetWindowTextW(hwnd, title, ARRAYSIZE(title));
    std::wstring t = title;
    if (t.size() > 40) t = t.substr(0, 39) + L"…";
    std::wstring proc = ProcessName(hwnd);
    return ToUtf8(proc.empty() ? t : t + L"  (" + proc + L")");
}

// 확대할 만한 창만 고른다: 보이고, 제목이 있고, 도구 창/숨은 앱 창이 아니고, 너무 작지 않은 창
bool IsCandidateWindow(HWND hwnd)
{
    if (!IsWindowVisible(hwnd) || IsIconic(hwnd) || GetWindow(hwnd, GW_OWNER)) return false;
    if (GetWindowLongW(hwnd, GWL_EXSTYLE) & WS_EX_TOOLWINDOW) return false;
    if (GetWindowTextLengthW(hwnd) == 0) return false;
    DWORD cloaked = 0;
    DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked));
    if (cloaked) return false;
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid == GetCurrentProcessId()) return false;
    RECT rc;
    GetClientRect(hwnd, &rc);
    return rc.right >= 160 && rc.bottom >= 120;
}

void RefreshWindows()
{
    g_windows.clear();
    EnumWindows([](HWND hwnd, LPARAM) -> BOOL {
        if (IsCandidateWindow(hwnd)) g_windows.push_back({ hwnd, WindowLabel(hwnd) });
        return TRUE;
    }, 0);
    if (g_selected && !IsWindow(g_selected)) g_selected = nullptr;
}

// ---------------------------------------------------------------------------
// 리소스: 로고(아이콘)와 픽셀 글꼴
// ---------------------------------------------------------------------------

// 실행 파일의 아이콘을 원하는 크기로 꺼내 텍스처로 만든다.
void LoadLogo(int size)
{
    g_logo.Reset();
    HICON icon = (HICON)LoadImageW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(IDI_APP), IMAGE_ICON, size, size, 0);
    if (!icon) return;
    ICONINFO ii;
    if (GetIconInfo(icon, &ii)) {
        std::vector<uint32_t> px((size_t)size * size);
        BITMAPINFO bi = {};
        bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bi.bmiHeader.biWidth = size;
        bi.bmiHeader.biHeight = -size;
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        bi.bmiHeader.biCompression = BI_RGB;
        HDC dc = GetDC(nullptr);
        GetDIBits(dc, ii.hbmColor, 0, size, px.data(), &bi, DIB_RGB_COLORS);
        ReleaseDC(nullptr, dc);
        if (ii.hbmColor) DeleteObject(ii.hbmColor);
        if (ii.hbmMask) DeleteObject(ii.hbmMask);

        D3D11_TEXTURE2D_DESC td = {};
        td.Width = td.Height = size;
        td.MipLevels = td.ArraySize = 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_IMMUTABLE;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        D3D11_SUBRESOURCE_DATA init = { px.data(), (UINT)size * 4, 0 };
        ComPtr<ID3D11Texture2D> tex;
        if (SUCCEEDED(g_device->CreateTexture2D(&td, &init, &tex)))
            g_device->CreateShaderResourceView(tex.Get(), nullptr, &g_logo);
        g_logoSize = size;
    }
    DestroyIcon(icon);
}

bool LoadFontResource(int id, void** data, int* size)
{
    HRSRC res = FindResourceW(nullptr, MAKEINTRESOURCEW(id), RT_RCDATA);
    if (!res) return false;
    HGLOBAL mem = LoadResource(nullptr, res);
    *data = mem ? LockResource(mem) : nullptr;
    *size = (int)SizeofResource(nullptr, res);
    return *data != nullptr;
}

void SetupFonts()
{
    ImGuiIO& io = ImGui::GetIO();
    io.Fonts->Clear();

    // 한글 + 화면에 쓰는 기호
    static ImVector<ImWchar> ranges;
    if (ranges.empty()) {
        ImFontGlyphRangesBuilder builder;
        builder.AddRanges(io.Fonts->GetGlyphRangesKorean());
        builder.AddText("…·×▼%");  // Neo둥근모 Pro에는 화살표와 ♥가 없어 화면 글에 쓰지 않는다
        builder.BuildRanges(&ranges);
    }

    // 픽셀 글꼴은 16px 기준이지만, 화면에서 조금 작게 보이도록 본문 14px, 덜 중요한 글 12px (x P)로 그린다.
    ImFontConfig cfg;
    cfg.FontDataOwnedByAtlas = false;  // 리소스 메모리라 해제하면 안 된다
    cfg.OversampleH = cfg.OversampleV = 1;
    cfg.PixelSnapH = true;

    void* data = nullptr;
    int size = 0;
    if (LoadFontResource(IDR_PIXEL_FONT, &data, &size)) {
        g_fontBody = io.Fonts->AddFontFromMemoryTTF(data, size, 14.0f * P, &cfg, ranges.Data);
        g_fontTitle = io.Fonts->AddFontFromMemoryTTF(data, size, 28.0f * P, &cfg, io.Fonts->GetGlyphRangesDefault());
        g_fontThin = io.Fonts->AddFontFromMemoryTTF(data, size, 12.0f * P, &cfg, ranges.Data);
    } else {
        ImFontConfig def;
        def.SizePixels = 14.0f * P;
        g_fontBody = g_fontTitle = g_fontThin = io.Fonts->AddFontDefault(&def);
    }
}

void SetupStyle()
{
    ImGuiStyle& st = ImGui::GetStyle();
    st = ImGuiStyle();
    ImGui::StyleColorsLight(&st);

    const float u = (float)P;  // 픽셀 단위
    st.WindowPadding = ImVec2(10 * u, 6 * u);
    st.FramePadding = ImVec2(5 * u, 3 * u);
    st.ItemSpacing = ImVec2(5 * u, 3 * u);
    st.ItemInnerSpacing = ImVec2(4 * u, 3 * u);
    st.IndentSpacing = 10 * u;
    st.ScrollbarSize = 8 * u;
    st.GrabMinSize = 6 * u;
    st.SeparatorTextBorderSize = u;
    st.SeparatorTextPadding = ImVec2(0, 2 * u);

    // 각지고 두꺼운 테두리
    st.WindowRounding = st.ChildRounding = st.FrameRounding = st.PopupRounding = 0;
    st.ScrollbarRounding = st.GrabRounding = st.TabRounding = 0;
    st.WindowBorderSize = 0;
    st.ChildBorderSize = 2 * u;
    st.FrameBorderSize = u;
    st.PopupBorderSize = u;

    // 선과 도형의 가장자리를 부드럽게 하지 않는다 (픽셀 느낌)
    st.AntiAliasedLines = false;
    st.AntiAliasedLinesUseTex = false;
    st.AntiAliasedFill = false;

    ImVec4* c = st.Colors;
    c[ImGuiCol_Text] = kSkyText;
    c[ImGuiCol_TextDisabled] = kSkySoft;
    c[ImGuiCol_WindowBg] = kWhite;
    c[ImGuiCol_ChildBg] = kWhite;
    c[ImGuiCol_PopupBg] = kWhite;
    c[ImGuiCol_Border] = kSky;
    c[ImGuiCol_BorderShadow] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_FrameBg] = kWhite;
    c[ImGuiCol_FrameBgHovered] = kSkyHover;
    c[ImGuiCol_FrameBgActive] = kSkyHover;
    c[ImGuiCol_Button] = kWhite;
    c[ImGuiCol_ButtonHovered] = kSkyHover;
    c[ImGuiCol_ButtonActive] = kSkyMid;
    c[ImGuiCol_Header] = kSkyMid;
    c[ImGuiCol_HeaderHovered] = kSkyHover;
    c[ImGuiCol_HeaderActive] = kSkyMid;
    c[ImGuiCol_CheckMark] = kSky;
    c[ImGuiCol_SliderGrab] = kSky;
    c[ImGuiCol_SliderGrabActive] = kSkyDeep;
    c[ImGuiCol_Separator] = kSky;
    c[ImGuiCol_SeparatorHovered] = kSky;
    c[ImGuiCol_SeparatorActive] = kSky;
    c[ImGuiCol_ScrollbarBg] = kWhite;
    c[ImGuiCol_ScrollbarGrab] = kSkyMid;
    c[ImGuiCol_ScrollbarGrabHovered] = kSky;
    c[ImGuiCol_ScrollbarGrabActive] = kSkyDeep;
    c[ImGuiCol_TableRowBg] = kWhite;
    c[ImGuiCol_TableRowBgAlt] = kSkyHover;
    c[ImGuiCol_TableBorderLight] = kSkyMid;
    c[ImGuiCol_TableBorderStrong] = kSky;
    c[ImGuiCol_NavHighlight] = kSkyDeep;
}

// Windows 배율에 맞는 픽셀 크기: 100%에서 4/3, 125%에서 5/3, 150%에서 2
float PixelScaleFor(float dpiScale) { return dpiScale * 4.0f / 3.0f; }

// 배율에 맞춰 픽셀 크기, 스타일, 글꼴, 로고를 다시 만든다.
void ApplyScale(float dpiScale)
{
    g_dpiScale = dpiScale;
    P = PixelScaleFor(dpiScale);
    SetupStyle();
    SetupFonts();
    LoadLogo((int)std::lround(30 * P));
}

// ---------------------------------------------------------------------------
// 창 / 스왑체인
// ---------------------------------------------------------------------------

void CreateRenderTarget()
{
    ComPtr<ID3D11Texture2D> backBuffer;
    g_swapChain->GetBuffer(0, IID_PPV_ARGS(&backBuffer));
    g_device->CreateRenderTargetView(backBuffer.Get(), nullptr, &g_rtv);
}

LRESULT HandleMainMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    // 확대 화면 위 메뉴를 그린 뒤에도 이 창의 메시지는 설정 창 컨텍스트로 처리한다.
    // 끝나면 원래 컨텍스트로 되돌린다: 메뉴를 그리는 도중(영역 지정하기, 영역 추천)에 편집 창을 만들면 창 활성화가 바뀌며
    // 이 창의 메시지가 그 자리에서 처리되는데, 되돌리지 않으면 메뉴가 그리지 않는 설정 창 컨텍스트로 이어 그려 꺼졌다.
    ImGuiContext* previous = ImGui::GetCurrentContext();
    if (g_mainCtx) ImGui::SetCurrentContext(g_mainCtx);
    const LRESULT result = HandleMainMessage(hwnd, msg, wp, lp);
    if (previous) ImGui::SetCurrentContext(previous);
    return result;
}

LRESULT HandleMainMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    if (ImGui_ImplWin32_WndProcHandler(hwnd, msg, wp, lp)) return 1;

    switch (msg) {
    case WM_SIZE:
        g_minimized = (wp == SIZE_MINIMIZED);
        if (!g_minimized && g_swapChain) {
            // 백버퍼를 붙잡고 있는 참조를 모두 놓아야 크기를 바꿀 수 있다.
            g_ctx->OMSetRenderTargets(0, nullptr, nullptr);
            g_rtv.Reset();
            g_swapChain->ResizeBuffers(0, LOWORD(lp), HIWORD(lp), DXGI_FORMAT_UNKNOWN, 0);
            CreateRenderTarget();
        }
        return 0;
    case WM_GETMINMAXINFO: {
        auto mmi = reinterpret_cast<MINMAXINFO*>(lp);
        mmi->ptMinTrackSize = { (LONG)(330 * P), (LONG)(330 * P) };
        return 0;
    }
    case WM_DPICHANGED: {
        // 픽셀 크기 P가 그대로면(예: 125% -> 100%) 창 크기도 그대로 두고 위치만 옮긴다.
        g_pendingDpi = HIWORD(wp) / 96.0f;
        const float newP = PixelScaleFor(g_pendingDpi);
        auto rc = reinterpret_cast<RECT*>(lp);
        RECT cur;
        GetWindowRect(hwnd, &cur);
        int w = (int)std::lround((cur.right - cur.left) * newP / P);
        int h = (int)std::lround((cur.bottom - cur.top) * newP / P);
        SetWindowPos(hwnd, nullptr, rc->left, rc->top, w, h, SWP_NOZORDER | SWP_NOACTIVATE);
        return 0;
    }
    case WM_SYSCOMMAND:
        if ((wp & 0xFFF0) == SC_KEYMENU) return 0;  // Alt 키로 메뉴가 열리지 않게
        break;
    case WM_CLOSE:
        g_open = false;
        ShowWindow(hwnd, SW_HIDE);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// ---------------------------------------------------------------------------
// 픽셀 스타일 위젯
// ---------------------------------------------------------------------------

ImU32 Col(const ImVec4& v) { return ImGui::GetColorU32(v); }

// 7x6 픽셀 하트
void DrawHeart(ImDrawList* dl, ImVec2 pos, ImU32 color)
{
    static const char* rows[] = { ".XX.XX.", "XXXXXXX", "XXXXXXX", ".XXXXX.", "..XXX..", "...X..." };
    const float u = (float)P;
    for (int y = 0; y < 6; y++)
        for (int x = 0; x < 7; x++)
            if (rows[y][x] == 'X')
                dl->AddRectFilled(ImVec2(pos.x + x * u, pos.y + y * u), ImVec2(pos.x + (x + 1) * u, pos.y + (y + 1) * u), color);
}

// 테두리 상자 안에 내용을 넣는다. 제목은 언더테일 대사처럼 "* "로 시작한다.
void HelpMarker(const char* text);

// 두 열의 아랫단을 맞추려고, 다음 상자의 최소 높이를 정하고 마지막 상자의 위치와 내용 높이를 남긴다.
float g_nextBoxMinHeight = 0;
struct BoxFit { float top = 0, natural = 0, bottom = 0; };
BoxFit g_lastBox;

// 대상 창 상자: 옅은 하늘색 바탕과 진한 하늘색 테두리(굵기는 다른 구역과 같음)로 눈에 띄게 한다.
// 안의 목록 칸과 버튼은 흰 바탕 그대로 두어 바탕에 묻히지 않게 한다.
void BeginBox(const char* id, const char* title, const Palette& palette, const char* help);
void BeginTargetBox(const char* id, const char* title)
{
    ImGui::PushStyleColor(ImGuiCol_ChildBg, kSkyHover);
    BeginBox(id, title, kTargetPalette, nullptr);
    ImGui::PopStyleColor();
}

// help가 있으면 제목 옆에 (?)를 붙인다.
void BeginBox(const char* id, const char* title, const Palette& palette, const char* help = nullptr)
{
    PushPalette(palette);
    g_lastBox.top = ImGui::GetCursorScreenPos().y;
    if (g_nextBoxMinHeight > 0) {
        ImGui::SetNextWindowSizeConstraints(ImVec2(0, g_nextBoxMinHeight), ImVec2(FLT_MAX, FLT_MAX));
        g_nextBoxMinHeight = 0;
    }
    ImGui::BeginChild(id, ImVec2(-FLT_MIN, 0), ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY);
    if (!title) return;  // 접는 머리글 아래에 붙는 상자는 제목을 쓰지 않는다
    ImGui::PushStyleColor(ImGuiCol_Text, palette.title);
    ImGui::Text("* %s", title);
    ImGui::PopStyleColor();
    if (help) HelpMarker(help);
}

void EndBox()
{
    // 늘린 상자도 내용만의 높이를 알 수 있게 끝 위치로 잰다.
    g_lastBox.natural = ImGui::GetCursorPosY() - ImGui::GetStyle().ItemSpacing.y + ImGui::GetStyle().WindowPadding.y;
    ImGui::EndChild();
    g_lastBox.bottom = ImGui::GetItemRectMax().y;
    PopPalette();
    ImGui::Dummy(ImVec2(0, 2.0f * P));
}

// 하트가 붙은 큰 버튼 (fill: 버튼을 채우는 색)
bool HeartButton(const char* label, ImVec4 fill, ImVec4 hover, ImVec4 active)
{
    ImGui::PushStyleColor(ImGuiCol_Button, fill);
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, hover);
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, active);
    ImGui::PushStyleColor(ImGuiCol_Text, kWhite);
    ImGui::PushStyleColor(ImGuiCol_Border, kSkyDeep);
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 2.0f * P);
    bool pressed = ImGui::Button(label, ImVec2(-FLT_MIN, 26.0f * P));
    ImGui::PopStyleVar();
    ImGui::PopStyleColor(5);

    // 글자 왼쪽에 하트
    ImVec2 min = ImGui::GetItemRectMin(), max = ImGui::GetItemRectMax();
    float textW = ImGui::CalcTextSize(label, nullptr, true).x;
    float cx = (min.x + max.x) * 0.5f - textW * 0.5f - 12.0f * P;
    float cy = (min.y + max.y) * 0.5f - 3.0f * P;
    DrawHeart(ImGui::GetWindowDrawList(), ImVec2(std::floor(cx), std::floor(cy)), Col(kWhite));
    return pressed;
}

// 네모 칸 체크박스: 켜지면 안쪽을 채운다 (색은 현재 색 묶음)
bool PixelCheckbox(const char* label, bool* value)
{
    const float u = (float)P;
    const float box = 11 * u;
    const float textH = ImGui::GetTextLineHeight();
    ImVec2 textSize = ImGui::CalcTextSize(label, nullptr, true);
    ImVec2 pos = ImGui::GetCursorScreenPos();
    float h = std::max(box, textH);

    bool pressed = ImGui::InvisibleButton(label, ImVec2(box + 5 * u + textSize.x, h));
    if (pressed) *value = !*value;
    bool hovered = ImGui::IsItemHovered();

    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImVec2 b0(pos.x, pos.y + std::floor((h - box) * 0.5f));
    ImVec2 b1(b0.x + box, b0.y + box);
    const Palette& p = *g_pal;
    dl->AddRectFilled(b0, b1, Col(hovered ? p.hover : kWhite));
    dl->AddRectFilled(b0, ImVec2(b1.x, b0.y + u), Col(p.fill));
    dl->AddRectFilled(ImVec2(b0.x, b1.y - u), b1, Col(p.fill));
    dl->AddRectFilled(b0, ImVec2(b0.x + u, b1.y), Col(p.fill));
    dl->AddRectFilled(ImVec2(b1.x - u, b0.y), b1, Col(p.fill));
    if (*value) dl->AddRectFilled(ImVec2(b0.x + 3 * u, b0.y + 3 * u), ImVec2(b1.x - 3 * u, b1.y - 3 * u), Col(p.fillActive));
    dl->AddText(ImVec2(b1.x + 5 * u, pos.y + std::floor((h - textH) * 0.5f)), Col(p.text), label);
    return pressed;
}

// 설명 글: 얇은 글꼴 + 현재 색 묶음의 연한 색, 줄바꿈
void Description(const char* text)
{
    ImGui::PushFont(g_fontThin);
    ImGui::PushStyleColor(ImGuiCol_Text, g_pal->soft);
    ImGui::PushTextWrapPos(0);
    ImGui::TextUnformatted(text);
    ImGui::PopTextWrapPos();
    ImGui::PopStyleColor();
    ImGui::PopFont();
}

// 바로 앞 위젯 옆에 (?)를 붙이고, 마우스를 올리면 설명을 보여 준다.
void HelpMarker(const char* text)
{
    ImGui::SameLine();
    ImGui::PushFont(g_fontThin);
    ImGui::TextDisabled("(?)");
    ImGui::PopFont();
    if (ImGui::BeginItemTooltip()) {
        ImGui::PushFont(g_fontThin);
        ImGui::PushTextWrapPos(ImGui::GetFontSize() * 18.0f);
        ImGui::TextUnformatted(text);
        ImGui::PopTextWrapPos();
        ImGui::PopFont();
        ImGui::EndTooltip();
    }
}

// 왼쪽에 이름, 오른쪽에 입력 위젯이 오는 한 줄
const float kLabelWidth = 68;
void RowLabel(const char* label)
{
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(label);
    ImGui::SameLine(kLabelWidth * P + ImGui::GetStyle().WindowPadding.x);
    ImGui::SetNextItemWidth(-FLT_MIN);
}

// RowLabel 다음에 부른다: 오른쪽에 (?)가 들어갈 자리를 남기고 입력 위젯 너비를 정한다.
void LeaveRoomForHelp()
{
    ImGui::PushFont(g_fontThin);
    float help = ImGui::CalcTextSize("(?)").x;
    ImGui::PopFont();
    ImGui::SetNextItemWidth(-(help + ImGui::GetStyle().ItemSpacing.x));
}

// ---------------------------------------------------------------------------
// 게임별 학습 기록
// ---------------------------------------------------------------------------

std::vector<std::wstring> g_profileNames;
std::wstring g_profileSelected;
GameProfile g_profileView;
bool g_profileViewValid = false;
std::wstring g_sessionGame;         // 마지막으로 확대한 게임. 아직 저장한 기록이 없어도 목록에 보여 준다
bool g_profileSelectedSaved = false;  // 고른 게임의 기록 파일이 있는지

std::wstring g_shareMessage;  // 가져오기/내보내기 결과

// 공유용 파일을 고르는 창. save면 저장할 위치를 고른다. 취소하면 빈 문자열
std::wstring PickProfileFile(bool save, const std::wstring& defaultName)
{
    wchar_t path[MAX_PATH] = {};
    wcsncpy_s(path, defaultName.c_str(), _TRUNCATE);
    OPENFILENAMEW ofn = { sizeof(ofn) };
    ofn.hwndOwner = g_hwnd;
    ofn.lpstrFilter = L"OpenScaler 학습 데이터 (*.json)\0*.json\0모든 파일\0*.*\0";
    ofn.lpstrFile = path;
    ofn.nMaxFile = MAX_PATH;
    ofn.lpstrDefExt = L"json";
    ofn.Flags = OFN_NOCHANGEDIR | (save ? OFN_OVERWRITEPROMPT : OFN_FILEMUSTEXIST);
    const BOOL ok = save ? GetSaveFileNameW(&ofn) : GetOpenFileNameW(&ofn);
    return ok ? std::wstring(path) : std::wstring();
}

void ImportProfileButton()
{
    if (!ImGui::Button("공유 데이터 가져오기")) return;
    const std::wstring file = PickProfileFile(false, L"");
    if (file.empty()) return;
    std::wstring name, message;
    if (AppImportProfile(file, name, message)) {
        g_profileSelected = name;
        g_profileViewValid = false;
        g_shareMessage = name + L": " + message;
    } else {
        g_shareMessage = message;
    }
}

void DrawShareMessage()
{
    if (g_shareMessage.empty()) return;
    ImGui::PushTextWrapPos(0);
    ImGui::TextUnformatted(ToUtf8(g_shareMessage).c_str());
    ImGui::PopTextWrapPos();
}

// 확대를 시작하거나 확대 중에 프레임 생성을 켜면 그 게임을 고른다. 그 뒤에 직접 다른 게임을 고르면 그대로 둔다.
void FollowActiveGame(const ScalingStatus& status)
{
    static HWND lastTarget = nullptr;
    static std::wstring lastName;
    static bool lastFrameGen = false;
    const GameProfile* active = status.active ? AppActiveProfile() : nullptr;
    const HWND target = active ? status.target : nullptr;
    const std::wstring name = active ? active->name : L"";
    const bool frameGen = AppSettings().frameGen;
    const bool sessionChanged = target != lastTarget || name != lastName;
    if (active && (sessionChanged || (frameGen && !lastFrameGen))) {
        g_sessionGame = name;
        g_profileSelected = name;
    }
    if (sessionChanged) g_profileViewValid = false;  // 확대를 끝내며 저장한 기록을 다시 읽는다
    lastTarget = target;
    lastName = name;
    lastFrameGen = frameGen;
}

void RefreshProfiles()
{
    g_profileNames = ListProfiles(ProfilesDirectory());
    auto listed = [](const std::wstring& name) { return std::find(g_profileNames.begin(), g_profileNames.end(), name) != g_profileNames.end(); };
    g_profileSelectedSaved = listed(g_profileSelected);
    if (!g_sessionGame.empty() && !listed(g_sessionGame))
        g_profileNames.insert(std::lower_bound(g_profileNames.begin(), g_profileNames.end(), g_sessionGame), g_sessionGame);
    if (std::find(g_profileNames.begin(), g_profileNames.end(), g_profileSelected) == g_profileNames.end()) {
        g_profileSelected = g_profileNames.empty() ? L"" : g_profileNames.front();
        g_profileViewValid = false;
    }
    if (!g_profileViewValid && !g_profileSelected.empty()) {
        g_profileView = GameProfile();
        g_profileView.name = g_profileSelected;
        g_profileView.Load(ProfilePath(ProfilesDirectory(), g_profileSelected));  // 파일이 없으면 빈 기록으로 보여 준다
        g_profileViewValid = true;
    }
}

// 점수 변화 그래프: 각진 테두리 안에 픽셀 굵기의 선으로 그린다. 점수가 모자라면 빈 판만 그려 자리를 지킨다.
void DrawScoreGraph(const std::vector<float>& motion, const std::vector<float>& blend)
{
    const float u = (float)P;
    ImVec2 size(ImGui::GetContentRegionAvail().x, 48 * u);
    ImVec2 p0 = ImGui::GetCursorScreenPos();
    ImVec2 p1(p0.x + size.x, p0.y + size.y);
    ImGui::Dummy(size);

    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(p0, p1, Col(kWhite));
    dl->AddRect(p0, p1, Col(g_pal->border), 0, 0, u);
    if (motion.size() < 2) return;

    float lo = 1e9f, hi = -1e9f;
    for (float v : motion) { lo = std::min(lo, v); hi = std::max(hi, v); }
    for (float v : blend) { lo = std::min(lo, v); hi = std::max(hi, v); }
    if (hi - lo < 1.0f) hi = lo + 1.0f;

    auto plot = [&](const std::vector<float>& values, ImU32 color) {
        for (size_t i = 1; i < values.size(); i++) {
            auto at = [&](size_t k) {
                float x = p0.x + 3 * u + (size.x - 6 * u) * k / (values.size() - 1);
                float y = p1.y - 3 * u - (size.y - 6 * u) * (values[k] - lo) / (hi - lo);
                return ImVec2(std::floor(x), std::floor(y));
            };
            dl->AddLine(at(i - 1), at(i), color, u);
        }
    };
    plot(blend, Col(g_pal->fill));
    plot(motion, Col(kSkyDeep));
}

void DrawLearning(const ScalingStatus& status)
{
    FollowActiveGame(status);
    RefreshProfiles();
    const GameProfile* active = AppActiveProfile();

    if (g_profileNames.empty()) {
        DrawScoreGraph({}, {});
        Description(kNoProfiles);
        if (g_inOverlay) return;
        ImportProfileButton();
        HelpMarker(kShareDesc);
        DrawShareMessage();
        return;
    }

    RowLabel("게임");
    std::string preview = ToUtf8(g_profileSelected);
    if (ImGui::BeginCombo("##profile", preview.c_str())) {
        for (auto& name : g_profileNames) {
            if (ImGui::Selectable(ToUtf8(name).c_str(), name == g_profileSelected)) {
                g_profileSelected = name;
                g_profileViewValid = false;
            }
        }
        ImGui::EndCombo();
    }

    // 지금 확대 중인 게임이면 저장 전 기록까지 바로 보여 준다.
    const bool isActive = status.active && active && active->name == g_profileSelected;
    const GameProfile* view = isActive ? active : (g_profileViewValid ? &g_profileView : nullptr);
    if (!view) return;

    // 보간과 외삽은 따로 배운다. 학습된 값은 몇 개가 기본값과 다른지만 보여 주고, 자세한 값은 (?)에 담는다.
    const FgParams defaults;
    for (int k = 0; k < 2; k++) {
        const FgLearner& l = view->Learner(k == 1);
        if (k == 1 && l.evalCount == 0) continue;  // 외삽을 쓴 적이 없으면 줄을 만들지 않는다
        const FgParams& p = l.params;
        const int differs = (p.cellPx != defaults.cellPx) + (p.coarseRadius != defaults.coarseRadius) + (p.smoothness != defaults.smoothness) +
                            (p.blendTol != defaults.blendTol) + (p.useMap != defaults.useMap);
        char text[192];
        snprintf(text, sizeof(text), k == 0 ? kLearnInterpFormat : kLearnExtrapFormat, l.evalCount, differs);
        Description(text);
        char detail[512];
        snprintf(detail, sizeof(detail),
                 "%s에 쓰는 값 (괄호는 기본값, 설정을 바꾼 횟수 %d회)\n"
                 "움직임을 찾는 칸 크기: %d픽셀 (%d)\n"
                 "움직임을 찾는 범위: %d (%d)\n"
                 "주변과 다른 움직임에 주는 벌점: %.4f (%.4f)\n"
                 "합성할 때 허용하는 밝기 차이: %.2f (%.2f)\n"
                 "화면 지도: %s (%s)",
                 k == 0 ? "보간" : "외삽", l.adoptedCount, p.cellPx, defaults.cellPx, p.coarseRadius, defaults.coarseRadius, p.smoothness, defaults.smoothness,
                 p.blendTol, defaults.blendTol, p.useMap ? "씀" : "안 씀", defaults.useMap ? "씀" : "안 씀");
        HelpMarker(detail);
    }
    // RIFE 채점 (RIFE를 쓴 적이 있을 때만)
    if (view->rife.evalCount > 0) {
        char heightText[32];
        if (view->rife.height > 0) snprintf(heightText, sizeof(heightText), "%dp", view->rife.height);
        else snprintf(heightText, sizeof(heightText), "정밀도 설정");
        char text[192];
        snprintf(text, sizeof(text), kLearnRifeFormat, view->rife.evalCount, view->rife.gain, heightText);
        Description(text);
        HelpMarker("같은 장면을 RIFE와 블록 매칭으로 함께 만들어 채점한 결과예요. 채점은 가린 게임 프레임과의 픽셀 차이라, 눈으로 보는 부드러움과는 다를 수 있어요.\n"
                   "입력은 신경망에 넣는 영상의 높이예요. 이 게임에서 점수와 시간이 맞는 크기를 골라요.");
    }
    // 그래프는 지금 고른 방식의 학습을 보여 준다.
    const bool showExtrap = FgModeOf(AppSettings()) == FG_MODE_EXTRAPOLATE;
    const FgLearner& shown = view->Learner(showExtrap);
    if (shown.history.size() >= 2) {
        DrawScoreGraph(shown.history, shown.baseline);
        Description(showExtrap ? kGraphLegendExtrap : kGraphLegend);
        HelpMarker("최근 채점 점수예요 (dB, 높을수록 정답에 가까워요). 진한 선이 연한 선보다 위에 있으면 학습한 값이 단순한 방법보다 나아요.");
    } else {
        DrawScoreGraph({}, {});
        Description(kNoHistory);
    }

    // 공유: 기준보다 얼마나 좋은지로 더 좋아졌는지 비교한다.
    bool enough = false;
    for (int k = 0; k < 2; k++) {
        int evals = 0;
        const float gain = view->Learner(k == 1).RecentGain(evals);
        if (evals == 0) continue;
        char text[160];
        snprintf(text, sizeof(text), kLearnGainFormat, k == 0 ? "보간:" : "외삽:", evals, gain);
        Description(text);
        enough = enough || evals >= kShareMinEvals;
    }
    if (!enough) Description(kShareNotYet);
    if (g_inOverlay) {
        Description(kOverlayShareNote);
        return;
    }
    ImGui::BeginDisabled(!g_profileSelectedSaved && view->interp.evalCount + view->extrap.evalCount == 0);  // 아직 내보낼 기록이 없다
    if (ImGui::Button("공유용으로 내보내기")) {
        const std::wstring file = PickProfileFile(true, ProfilePath(L"", g_profileSelected).substr(1));
        if (!file.empty())
            g_shareMessage = AppExportProfile(g_profileSelected, file) ? L"내보냈어요: " + file : L"파일을 저장하지 못했어요.";
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImportProfileButton();
    HelpMarker(kShareDesc);
    DrawShareMessage();

    ImGui::BeginDisabled(isActive || !g_profileSelectedSaved);
    if (ImGui::Button("이 게임 기록 지우기")) {
        DeleteFileW(ProfilePath(ProfilesDirectory(), g_profileSelected).c_str());
        if (g_sessionGame == g_profileSelected) g_sessionGame.clear();
        g_profileViewValid = false;
    }
    ImGui::EndDisabled();
}

// ---------------------------------------------------------------------------
// 화면 구성
// ---------------------------------------------------------------------------

// 설정 구역들. 설정 창(두 열)과 확대 화면 위 메뉴(한 열)가 함께 쓴다.
void DrawUpscaleBox(Settings& s, bool& changed)
{
    BeginBox("##upscale", "업스케일", kSkyPalette);
    RowLabel("알고리즘");
    LeaveRoomForHelp();
    if (ImGui::Combo("##mode", &s.mode, kModeNames, MODE_COUNT)) changed = true;
    HelpMarker(kModeDescriptions[s.mode]);

    RowLabel("샤프닝");
    LeaveRoomForHelp();
    ImGui::SliderFloat("##sharp", &s.sharpness, 0.0f, 1.0f, s.sharpness <= 0.0f ? "끔" : "%.2f");
    if (ImGui::IsItemDeactivatedAfterEdit()) changed = true;
    HelpMarker(kSharpnessDesc);

    if (PixelCheckbox("정수배 스케일링", &s.integerScale)) changed = true;
    HelpMarker(kIntegerDesc);
    EndBox();
}

void DrawFrameGenBox(Settings& s, const ScalingStatus& status, bool& changed)
{
    BeginBox("##framegen", "프레임 생성", kSkyPalette);
    if (PixelCheckbox("프레임 생성 켜기", &s.frameGen)) changed = true;
    HelpMarker("게임 프레임 사이에 새 프레임을 만들어 넣어 화면을 부드럽게 해요. 보간은 화면이 한 프레임 늦어져요.");
    const int fgMode = FgModeOf(s);

    // 방식: 생성기와 보간/외삽을 하나로 묶었다. 기본값은 RIFE 보간이다 (2026-11-30, 실제 게임에서 눈으로 보기에 가장 나았다).
    // 목록 순서와 FgMode 값이 다르다.
    static const char* const kFgModeNames[FG_MODE_COUNT] = { "RIFE 보간 (기본)", "블록 매칭 보간", "블록 매칭 외삽" };
    static const int kModeOrder[FG_MODE_COUNT] = { FG_MODE_RIFE, FG_MODE_BLOCK, FG_MODE_EXTRAPOLATE };
    int modeIndex = 0;
    for (int i = 0; i < FG_MODE_COUNT; i++)
        if (kModeOrder[i] == fgMode) modeIndex = i;
    RowLabel("방식");
    LeaveRoomForHelp();
    if (ImGui::Combo("##fgmode", &modeIndex, kFgModeNames, IM_ARRAYSIZE(kFgModeNames))) {
        SetFgMode(s, kModeOrder[modeIndex]);
        changed = true;
    }
    {
        static const char* const kModeDescs[FG_MODE_COUNT] = { kModeBlockDesc, kModeRifeDesc, kModeExtrapolateDesc };
        char help[1024];
        snprintf(help, sizeof(help), "%s\n\n"
                 "RIFE 보간: 기본값이에요. 움직임이 자연스럽고 덜 깨져요. GPU를 더 쓰고, 준비하는 몇 초 동안과 rife 폴더가 없을 때는 블록 매칭을 써요.\n"
                 "블록 매칭 보간: GPU가 모자라 RIFE가 끊길 때 고르세요. 가볍고, 쓸수록 게임별 학습이 그 게임에 맞춰요.\n"
                 "블록 매칭 외삽: 화면이 늦어지는 것이 싫을 때 고르세요. 일정하게 움직이는 리듬게임 노트에 잘 맞아요.", kModeDescs[fgMode]);
        HelpMarker(help);
    }
    if (fgMode == FG_MODE_RIFE) {
        if (!RifeEngine::FilesExist(RifeEngine::DefaultDirectory())) Description(kRifeMissing);
        else if (status.fgRifeTooSlow) Description(kRifeTooSlow);
        else if (status.fgRifeState == 0) Description(kRifeLoading);
        else if (status.fgRifeState == 2) Description(kRifeFailed);
    }

    static const char* const kMultiplierNames[] = { "자동 (주사율까지)", "2배", "3배", "4배" };
    int multiplierIndex = s.fgMultiplier >= 2 ? s.fgMultiplier - 1 : 0;
    RowLabel("배수");
    LeaveRoomForHelp();
    if (ImGui::Combo("##fgmult", &multiplierIndex, kMultiplierNames, IM_ARRAYSIZE(kMultiplierNames))) {
        s.fgMultiplier = multiplierIndex == 0 ? 0 : multiplierIndex + 1;
        changed = true;
    }
    HelpMarker("자동이면 게임 프레임 사이를 모니터 주사율까지 채워요.");
    static const char* const kQualityNames[] = { "낮음 (빠름)", "기본", "높음 (느림)" };
    RowLabel("정밀도");
    LeaveRoomForHelp();
    if (ImGui::Combo("##fgquality", &s.fgQuality, kQualityNames, IM_ARRAYSIZE(kQualityNames))) changed = true;
    HelpMarker("움직임을 찾는 영상의 해상도예요. 높을수록 작은 물체까지 정확하지만 계산이 늘어요.\n"
               "RIFE가 제때 끝나지 못하면 자동으로 낮춰요.");
    // 화면 지도는 블록 매칭에만 쓰이므로 그때만 보여 준다. 움직임 시각화는 없어진 것처럼 보이지 않게 흐리게 남긴다.
    if (fgMode != FG_MODE_RIFE) {
        static const char* const kMapNames[] = { "자동", "끔" };
        RowLabel("화면 지도");
        LeaveRoomForHelp();
        if (ImGui::Combo("##fgmap", &s.fgPreset, kMapNames, IM_ARRAYSIZE(kMapNames))) changed = true;
        HelpMarker("게임별 학습이 쌓은 화면 지도(자주 움직이는 곳과 방향)를 움직임 찾기에 참고해요.\n"
                   "자동이면 채점에서 더 좋게 나올 때만 써요.");
    }
    ImGui::BeginDisabled(fgMode == FG_MODE_RIFE);
    if (PixelCheckbox("움직임 시각화", &s.fgVisualize)) changed = true;
    ImGui::EndDisabled();
    HelpMarker("찾아낸 움직임을 색으로 보여 줘요. 방향은 색, 빠르기는 진하기예요.\n"
               "블록 매칭 방식에서만 쓸 수 있어요. RIFE는 신경망이 화면을 바로 만들어서 보여 줄 움직임이 없어요.");
    if (PixelCheckbox("고정 UI 보호", &s.fgStillUi)) changed = true;
    HelpMarker("체력이나 핫바처럼 늘 같은 자리에 있는 UI를 만든 프레임에서도 원래 모습 그대로 둬요.\n"
               "멈춰 있어야 할 UI 말고 다른 곳이 어색하게 멈춰 보이면 꺼 보세요. 꺼도 저장된 상자는 지워지지 않아요.");
    ImGui::BeginDisabled(!s.fgStillUi);
    if (PixelCheckbox("고정 UI 시각화", &s.fgShowStill)) changed = true;
    ImGui::EndDisabled();
    HelpMarker("늘 같은 자리에 있어 지키는 UI(체력, 핫바 등)의 상자를 확대 화면에 테두리로 보여 줘요. 프레임 생성을 켰을 때만 보여요.\n"
               "실선: 이 게임에 저장된 상자예요. 숫자는 확신도(1~8)로, 확대할 때마다 다시 확인되면 올라가요.\n"
               "점선: 이번에 새로 찾은 상자예요. 화면이 20초쯤 움직이면 저장돼요.\n"
               "메뉴처럼 그 UI가 없는 화면으로 넘어가면 상자를 쉬게 하고, 돌아오면 다시 켜요.\n"
               "상자가 없는 UI도 한동안 그대로면 지켜요. 상자는 다음 확대에서 처음부터 지킬 곳이에요.");

    // 프레임 생성 영역: 확대 중인 게임의 프로필에 저장한다.
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("영역");
    HelpMarker(kRegionDesc);
    {
        const GameProfile* profile = AppActiveProfile();
        const bool editing = AppRegionEditing();
        char regionText[128];
        if (!status.active) snprintf(regionText, sizeof(regionText), "%s", kRegionIdle);
        else if (editing) snprintf(regionText, sizeof(regionText), "%s", kRegionEditing);
        else if (profile && profile->HasRegion())
            snprintf(regionText, sizeof(regionText), kRegionFormat, (int)std::lround(profile->regionW * 100), (int)std::lround(profile->regionH * 100),
                     (int)std::lround(profile->regionW * status.srcW), (int)std::lround(profile->regionH * status.srcH));
        else snprintf(regionText, sizeof(regionText), "%s", kRegionNone);
        Description(regionText);
        ImGui::BeginDisabled(!status.active);
        if (editing) {
            if (ImGui::Button("저장")) AppRegionEditEnd(true);
            ImGui::SameLine();
            if (ImGui::Button("취소")) AppRegionEditEnd(false);
        } else {
            if (ImGui::Button("영역 지정하기")) {
                AppRegionEditBegin();
                g_regionAdvice = nullptr;
            }
            ImGui::SameLine();
            if (ImGui::Button("영역 추천")) {
                static const char* const kAdvice[] = { nullptr, kRegionAdviceNotEnough, kRegionAdviceStill, kRegionAdviceEverywhere };
                const int advice = AppRegionRecommend();
                g_regionAdvice = advice >= 0 && advice < 4 ? kAdvice[advice] : kRegionAdviceNoFg;
            }
            HelpMarker(kRegionRecommendHelp);
            if (profile && profile->HasRegion()) {
                ImGui::SameLine();
                if (ImGui::Button("영역 지우기")) {
                    AppRegionClear();
                    g_regionAdvice = nullptr;
                }
            }
        }
        ImGui::EndDisabled();
        if (g_regionAdvice && status.active && !editing) Description(g_regionAdvice);
    }
    if (status.fgActive) {
        char fgText[160];
        if (status.fgNoRoom) snprintf(fgText, sizeof(fgText), kFgNoRoomFormat, status.fgRealFps);
        else if (status.fgRifeState == 1) snprintf(fgText, sizeof(fgText), kFgRifeFormat, status.fgRealFps, status.fgRifeMs, status.fgSynthMs);
        else snprintf(fgText, sizeof(fgText), kFgStatusFormat, status.fgRealFps, status.fgEstimateMs, status.fgSynthMs);
        Description(fgText);
    }
    EndBox();
}

// 접는 머리글 (단축키, 슬로모션 테스트). 기본으로 접혀 있다.
// ImGui의 CollapsingHeader는 칸 바깥 여백까지 넓어져 두 열이 겹치므로, 상자와 같은 폭으로 직접 그린다.
bool FoldHeader(const char* label)
{
    const float u = (float)P;
    ImGuiStorage* storage = ImGui::GetStateStorage();
    const ImGuiID id = ImGui::GetID(label);
    bool open = storage->GetBool(id, false);
    const float h = ImGui::GetTextLineHeight() + ImGui::GetStyle().FramePadding.y * 2;
    const ImVec2 p0 = ImGui::GetCursorScreenPos();
    const ImVec2 p1(p0.x + ImGui::GetContentRegionAvail().x, p0.y + h);
    if (ImGui::InvisibleButton(label, ImVec2(p1.x - p0.x, h))) {
        open = !open;
        storage->SetBool(id, open);
    }
    const bool hovered = ImGui::IsItemHovered();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(p0, p1, Col(hovered ? kSkyMid : kSkyHover));
    dl->AddRect(p0, p1, Col(kSky), 0, 0, 2 * u);
    // 삼각형: 접혀 있으면 오른쪽, 펼치면 아래
    const float cx = p0.x + 9 * u, cy = std::floor((p0.y + p1.y) * 0.5f), r = 4 * u;
    if (open) dl->AddTriangleFilled(ImVec2(cx - r, cy - r * 0.6f), ImVec2(cx + r, cy - r * 0.6f), ImVec2(cx, cy + r * 0.8f), Col(kSkyDeep));
    else dl->AddTriangleFilled(ImVec2(cx - r * 0.6f, cy - r), ImVec2(cx - r * 0.6f, cy + r), ImVec2(cx + r * 0.8f, cy), Col(kSkyDeep));
    dl->AddText(ImVec2(p0.x + 18 * u, p0.y + ImGui::GetStyle().FramePadding.y), Col(kSkyDeep), label);
    return open;
}

// 슬로모션 테스트: 자주 쓰지 않으므로 접어 둔다.
void DrawSlowMoBox(Settings& s, const ScalingStatus& status, bool& changed)
{
    if (!FoldHeader("슬로모션 테스트")) {
        ImGui::Dummy(ImVec2(0, 2.0f * P));
        return;
    }
    BeginBox("##slowmo", nullptr, kSkyPalette);
    static const char* const kSlowMoFpsNames[] = { "모니터 주사율", "120Hz", "144Hz", "180Hz", "240Hz" };
    static const int kSlowMoFpsValues[] = { 0, 120, 144, 180, 240 };
    int slowMoFpsIndex = 0;
    for (int i = 0; i < IM_ARRAYSIZE(kSlowMoFpsValues); i++)
        if (kSlowMoFpsValues[i] == s.slowMoTargetFps) slowMoFpsIndex = i;
    RowLabel("주사율");
    LeaveRoomForHelp();
    if (ImGui::Combo("##slowmofps", &slowMoFpsIndex, kSlowMoFpsNames, IM_ARRAYSIZE(kSlowMoFpsNames))) {
        s.slowMoTargetFps = kSlowMoFpsValues[slowMoFpsIndex];
        changed = true;
    }
    {
        char help[512];
        snprintf(help, sizeof(help), "%s\n\n몇 Hz 모니터에서 보일 장면을 만들지 정해요. 게임 프레임 사이를 그만큼 채워요.\n"
                 "모니터 주사율이 120Hz보다 낮으면 120Hz로 만들어요.", kSlowMoDesc);
        HelpMarker(help);
    }
    static const char* const kSlowMoSecondNames[] = { "1초", "2초", "3초" };
    int slowMoSecondIndex = std::clamp(s.slowMoSeconds - 1, 0, 2);
    RowLabel("녹화 길이");
    LeaveRoomForHelp();
    if (ImGui::Combo("##slowmoseconds", &slowMoSecondIndex, kSlowMoSecondNames, IM_ARRAYSIZE(kSlowMoSecondNames))) {
        s.slowMoSeconds = slowMoSecondIndex + 1;
        changed = true;
    }
    HelpMarker("방식과 정밀도는 위 프레임 생성 설정을 따라요.\n"
               "느린 GPU에서도 모든 장면을 만들 수 있지만, 실제 지연과 끊김은 이 테스트로 확인할 수 없어요.");
    {
        char slowMoText[96];
        const int frames = SlowMoFps(s, status.refreshHz) * s.slowMoSeconds;
        switch (status.slowMoState) {
        case SLOWMO_WAITING: snprintf(slowMoText, sizeof(slowMoText), "%s", kSlowMoWaiting); break;
        case SLOWMO_RECORDING: snprintf(slowMoText, sizeof(slowMoText), "%s", kSlowMoRecording); break;
        case SLOWMO_GENERATING: snprintf(slowMoText, sizeof(slowMoText), kSlowMoGenerating, status.slowMoDone, status.slowMoTotal); break;
        case SLOWMO_PLAYING: snprintf(slowMoText, sizeof(slowMoText), kSlowMoPlaying, status.slowMoDone, status.slowMoTotal); break;
        default:
            if (status.active) snprintf(slowMoText, sizeof(slowMoText), kSlowMoPlan, s.slowMoSeconds, frames, frames / status.refreshHz);
            else snprintf(slowMoText, sizeof(slowMoText), "%s", kSlowMoIdle);
        }
        Description(slowMoText);
    }
    ImGui::BeginDisabled(!status.active);
    if (HeartButton(status.slowMoState == SLOWMO_OFF ? "3초 뒤 녹화" : "슬로모션 끝내기", kSkyDeep, kSkyLift, kSkyPress))
        AppSlowMoToggle(3.0);
    ImGui::EndDisabled();
    EndBox();
}

void DrawLearningBox(Settings& s, const ScalingStatus& status, bool& changed)
{
    BeginBox("##learning", "게임별 학습", kSkyPalette);
    if (PixelCheckbox("게임별 학습 켜기", &s.fgLearn)) changed = true;
    HelpMarker(kLearnDesc);
    DrawLearning(status);
    EndBox();
}

void DrawOptionsBox(Settings& s, bool& changed)
{
    BeginBox("##options", "화면 표시 · 마우스", kSkyPalette);
    if (PixelCheckbox("비교 모드", &s.compare)) changed = true;
    HelpMarker("화면을 반으로 나눠 왼쪽은 일반 확대(Bilinear, 프레임 생성 없음), 오른쪽은 OpenScaler 결과로 보여 줘요.");
    if (PixelCheckbox("상태 표시 항상 켜기", &s.osdAlways)) changed = true;
    HelpMarker("확대 화면 왼쪽 위에 알고리즘, 해상도, FPS를 계속 표시해요.\n끄면 설정을 바꿀 때만 잠깐 표시해요.");
    if (PixelCheckbox("커서 속도 보정", &s.adjustCursorSpeed)) changed = true;
    HelpMarker("확대하면 커서가 배율만큼 빨라져요.\n켜면 확대 중에만 Windows 마우스 속도를 낮춰 원래 속도에 맞추고, "
               "끝나면 되돌려요.");
    EndBox();
}

void DrawHotkeys()
{
    if (!FoldHeader("단축키")) return;
    PushPalette(kSkyPalette);
    if (ImGui::BeginTable("##hotkeys", 2, ImGuiTableFlags_RowBg)) {
        ImGui::TableSetupColumn("key", ImGuiTableColumnFlags_WidthFixed, 135.0f * P);
        for (auto& h : kHotkeys) {
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(h[0]);
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(h[1]);
        }
        ImGui::EndTable();
    }
    PopPalette();
}

// 확대 화면 위 메뉴: 한 열로 차례대로
void DrawSettingsBoxes(Settings& s, const ScalingStatus& status, bool& changed)
{
    DrawUpscaleBox(s, changed);
    DrawFrameGenBox(s, status, changed);
    DrawLearningBox(s, status, changed);
    DrawOptionsBox(s, changed);
    DrawSlowMoBox(s, status, changed);
}

void DrawUi()
{
    Settings& s = AppSettings();
    ScalingStatus status = AppGetStatus();
    bool changed = false;
    const float u = (float)P;

    if (status.active) g_selected = status.target;
    if (g_selected && !IsWindow(g_selected)) g_selected = nullptr;

    ImGuiIO& io = ImGui::GetIO();
    ImGui::SetNextWindowPos(ImVec2(0, 0));
    ImGui::SetNextWindowSize(io.DisplaySize);
    ImGui::Begin("##main", nullptr,
                 ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
                     ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings |
                     ImGuiWindowFlags_NoBringToFrontOnFocus);

    // 머리말: 로고 + 이름 + 버전
    if (g_logo) {
        ImGui::Image((ImTextureID)g_logo.Get(), ImVec2((float)g_logoSize, (float)g_logoSize));
        ImGui::SameLine(0, 6 * u);
    }
    // 제목: "Open"은 연한 하늘색, "Scaler"는 진한 하늘색. 버전 설명은 같은 줄 오른쪽에 아래를 맞춰 쓴다.
    const float titleTop = ImGui::GetCursorPosY();
    ImGui::PushFont(g_fontTitle);
    const float titleH = ImGui::GetTextLineHeight();
    ImGui::SetCursorPosY(titleTop + std::max(0.0f, ((float)g_logoSize - titleH) * 0.5f));
    ImGui::TextColored(kSky, "Open");
    ImGui::SameLine(0, 0);
    ImGui::TextColored(kSkyDeep, "Scaler");
    ImGui::PopFont();
    ImGui::SameLine(0, 8 * u);
    ImGui::PushFont(g_fontThin);
    ImGui::SetCursorPosY(titleTop + std::max(0.0f, ((float)g_logoSize - titleH) * 0.5f) + titleH - ImGui::GetTextLineHeight() - 2 * u);
    ImGui::PopFont();
    Description(kSubtitle);
    ImGui::SetCursorPosY(std::max(ImGui::GetCursorPosY(), titleTop + (float)g_logoSize + ImGui::GetStyle().ItemSpacing.y));
    ImGui::Dummy(ImVec2(0, 1 * u));

    // 대상 창과 시작/중지
    BeginTargetBox("##target", "대상 창");
    {
        const char* refreshLabel = "새로고침";
        float refreshWidth = ImGui::CalcTextSize(refreshLabel).x + ImGui::GetStyle().FramePadding.x * 2;
        std::string preview = g_selected ? WindowLabel(g_selected) : "확대할 창을 고르세요";
        ImGui::SetNextItemWidth(-refreshWidth - ImGui::GetStyle().ItemSpacing.x);
        ImGui::BeginDisabled(status.active);
        if (ImGui::BeginCombo("##target", preview.c_str(), ImGuiComboFlags_HeightLarge)) {
            if (ImGui::IsWindowAppearing()) RefreshWindows();
            if (g_windows.empty()) ImGui::TextDisabled("확대할 수 있는 창이 없어요");
            for (auto& w : g_windows) {
                if (ImGui::Selectable(w.label.c_str(), w.hwnd == g_selected)) g_selected = w.hwnd;
            }
            ImGui::EndCombo();
        }
        ImGui::SameLine();
        if (ImGui::Button(refreshLabel)) RefreshWindows();
        ImGui::EndDisabled();

        if (status.active) {
            if (HeartButton("확대 중지", kSkyDeep, kSkyLift, kSkyPress)) AppStopScaling();
        } else {
            ImGui::BeginDisabled(!g_selected);
            if (HeartButton("확대 시작", kSkyDeep, kSkyLift, kSkyPress)) {
                HWND target = g_selected;
                if (IsIconic(target)) ShowWindow(target, SW_RESTORE);
                AppStartScaling(target);
                SetForegroundWindow(target);  // 게임 창이 활성 상태여야 마우스 좌표 변환이 동작한다
            }
            ImGui::EndDisabled();
        }

        // 상태: 확대 중이면 진한 하트, 대기 중이면 연한 하트
        ImVec2 p = ImGui::GetCursorScreenPos();
        float lineH = ImGui::GetTextLineHeight();
        DrawHeart(ImGui::GetWindowDrawList(), ImVec2(p.x, std::floor(p.y + (lineH - 6 * u) * 0.5f)),
                  Col(status.active ? kSkyDeep : kSky));
        ImGui::Dummy(ImVec2(7 * u, lineH));
        ImGui::SameLine();
        if (status.active) {
            ImGui::Text("확대 중  %u×%u > %u×%u", status.srcW, status.srcH, status.dstW, status.dstH);
            char fps[64];
            snprintf(fps, sizeof(fps), kFpsFormat, status.outputFps, status.captureFps);
            Description(fps);
            HelpMarker("확대 화면이 이 창을 가리면 Alt+Shift+M으로 확대 화면 위에 메뉴를 띄우거나, Alt+Shift+S로 중지할 수 있어요.");
        } else {
            ImGui::TextUnformatted("대기 중");
            HelpMarker("게임을 창 모드로, 모니터보다 낮은 해상도로 실행한 뒤 위 목록에서 고르세요.\n"
                       "게임 창에서 Alt+Shift+S를 눌러도 시작돼요.\n"
                       "확대 화면이 이 창을 가리면 Alt+Shift+S로 중지합니다.");
        }
        // 단축키를 다른 프로그램(먼저 띄운 OpenScaler 등)이 쓰고 있으면 알린다. 비면 메인 루프가 다시 등록한다.
        if (const char* missing = AppHotkeyWarning()) {
            char text[192];
            snprintf(text, sizeof(text), kHotkeyBusyFormat, missing);
            Description(text);
            HelpMarker("OpenScaler가 이미 하나 떠 있거나 다른 프로그램이 같은 단축키를 쓰고 있어요. 그 프로그램을 끄면 몇 초 안에 다시 등록돼요.");
        }
    }
    EndBox();

    // 왼쪽 열: 업스케일, 프레임 생성, 단축키 / 오른쪽 열: 게임별 학습, 화면 표시 · 마우스, 슬로모션 테스트.
    // 창이 좁으면 한 열로 그린다.
    const bool twoColumns = ImGui::GetContentRegionAvail().x >= 560.0f * P;
    ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, ImVec2(3 * u, 0));
    if (twoColumns && ImGui::BeginTable("##columns", 2, ImGuiTableFlags_SizingStretchSame | ImGuiTableFlags_NoPadOuterX)) {
        // 프레임 생성(왼쪽)과 화면 표시 · 마우스(오른쪽)의 아랫단을 맞춘다. 지난 프레임에 잰 값으로,
        // 내용이 더 아래까지 오는 쪽은 그대로 두고 다른 쪽 상자를 그 아랫단까지 늘린다.
        static BoxFit fit[2];
        float minHeight[2] = { 0, 0 };
        const int tall = fit[0].top + fit[0].natural >= fit[1].top + fit[1].natural ? 0 : 1;
        if (fit[tall].bottom > 0) minHeight[1 - tall] = fit[tall].bottom - fit[1 - tall].top;
        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        DrawUpscaleBox(s, changed);
        g_nextBoxMinHeight = minHeight[0];
        DrawFrameGenBox(s, status, changed);
        fit[0] = g_lastBox;
        ImGui::TableNextColumn();
        DrawLearningBox(s, status, changed);
        g_nextBoxMinHeight = minHeight[1];
        DrawOptionsBox(s, changed);
        fit[1] = g_lastBox;
        // 단축키와 슬로모션 테스트는 같은 높이에서 시작한다.
        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        DrawHotkeys();
        ImGui::TableNextColumn();
        DrawSlowMoBox(s, status, changed);
        ImGui::EndTable();
    } else {
        DrawSettingsBoxes(s, status, changed);
        DrawHotkeys();
    }
    ImGui::PopStyleVar();


    ImGui::End();

    if (changed) AppSettingsChanged();
}

// 확대 화면 가운데의 팝업: 제목, 설명, 버튼 두 개. 누른 버튼의 번호(1, 2)를 돌려준다.
int PromptBox(const char* id, const char* title, const char* desc, const char* yes, const char* no)
{
    const float u = (float)P;
    ImGuiIO& io = ImGui::GetIO();
    // 팝업은 창 안에서 열어야 하므로 보이지 않는 창을 하나 둔다.
    ImGui::SetNextWindowPos(ImVec2(0, 0));
    ImGui::SetNextWindowSize(ImVec2(1, 1));
    ImGui::Begin("##prompthost", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoSavedSettings |
                     ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav);
    if (!ImGui::IsPopupOpen(id)) ImGui::OpenPopup(id);
    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(std::min(io.DisplaySize.x - 32 * u, 400.0f * u), 0));
    ImGui::PushStyleVar(ImGuiStyleVar_PopupBorderSize, 2 * u);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(12 * u, 10 * u));
    ImGui::PushStyleColor(ImGuiCol_Border, kSky);
    int pressed = 0;
    if (ImGui::BeginPopupModal(id, nullptr, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoSavedSettings)) {
        // 언더테일 대사처럼 "* "로 시작하고 하트를 붙인다.
        ImVec2 p = ImGui::GetCursorScreenPos();
        const float lineH = ImGui::GetTextLineHeight();
        DrawHeart(ImGui::GetWindowDrawList(), ImVec2(p.x, std::floor(p.y + (lineH - 6 * u) * 0.5f)), Col(kSkyDeep));
        ImGui::Dummy(ImVec2(7 * u, lineH));
        ImGui::SameLine();
        ImGui::PushStyleColor(ImGuiCol_Text, kSkyDeep);
        ImGui::PushTextWrapPos(0);
        ImGui::Text("* %s", title);
        ImGui::PopTextWrapPos();
        ImGui::PopStyleColor();
        ImGui::Dummy(ImVec2(0, 2 * u));
        Description(desc);
        ImGui::Dummy(ImVec2(0, 4 * u));
        const float spacing = ImGui::GetStyle().ItemSpacing.x;
        const float half = (ImGui::GetContentRegionAvail().x - spacing) * 0.5f;
        ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 2 * u);
        ImGui::PushStyleColor(ImGuiCol_Button, kSkyDeep);
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, kSkyLift);
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, kSkyPress);
        ImGui::PushStyleColor(ImGuiCol_Text, kWhite);
        ImGui::PushStyleColor(ImGuiCol_Border, kSkyDeep);
        if (ImGui::Button(yes, ImVec2(half, 28 * u))) pressed = 1;
        ImGui::PopStyleColor(5);
        ImGui::SameLine();
        if (ImGui::Button(no, ImVec2(half, 28 * u))) pressed = 2;
        ImGui::PopStyleVar();
        if (pressed) ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }
    ImGui::PopStyleColor();
    ImGui::PopStyleVar(2);
    ImGui::End();
    return pressed;
}

// "추천 영역 계산 중..." 안내: 화면 위쪽 가운데. 누를 수 없고, 그동안 게임을 계속 조작한다.
void ComputingBanner(const OverlayView& view)
{
    const float u = (float)P;
    ImGuiIO& io = ImGui::GetIO();
    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, 12 * u), ImGuiCond_Always, ImVec2(0.5f, 0));
    ImGui::SetNextWindowSize(ImVec2(std::min(io.DisplaySize.x - 32 * u, 400.0f * u), 0));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 2 * u);
    ImGui::PushStyleColor(ImGuiCol_Border, kSky);
    ImGui::Begin("##computing", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_AlwaysAutoResize |
                     ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav);
    ImGui::PopStyleColor();
    ImGui::PopStyleVar();
    ImVec2 p = ImGui::GetCursorScreenPos();
    const float lineH = ImGui::GetTextLineHeight();
    // 하트가 깜박이며 기다리는 중임을 보여 준다.
    const bool blink = std::fmod(ImGui::GetTime(), 1.0) < 0.5;
    DrawHeart(ImGui::GetWindowDrawList(), ImVec2(p.x, std::floor(p.y + (lineH - 6 * u) * 0.5f)), Col(blink ? kSkyDeep : kSkyMid));
    ImGui::Dummy(ImVec2(7 * u, lineH));
    ImGui::SameLine();
    ImGui::TextColored(kSkyDeep, "* %s", kComputingTitle);
    char text[192];
    if (view.still) snprintf(text, sizeof(text), "%s", kComputingStill);
    else snprintf(text, sizeof(text), kComputingFormat, std::min(view.seconds, view.needSeconds), view.needSeconds);
    Description(text);
    // 진행 막대
    const float w = ImGui::GetContentRegionAvail().x;
    ImVec2 b0 = ImGui::GetCursorScreenPos();
    ImVec2 b1(b0.x + w, b0.y + 4 * u);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRect(b0, b1, Col(kSky), 0, 0, u);
    const float done = (float)std::clamp(view.seconds / std::max(1.0, view.needSeconds), 0.0, 1.0);
    dl->AddRectFilled(ImVec2(b0.x + u, b0.y + u), ImVec2(b0.x + u + std::floor((w - 2 * u) * done), b1.y - u), Col(kSkyDeep));
    ImGui::Dummy(ImVec2(w, 4 * u));
    ImGui::End();
}

// 메뉴를 닫은 뒤 다시 여는 단축키를 잠깐 알려 준다: 화면 위쪽 가운데, 누를 수 없고 끝에서 흐려진다.
void MenuHintBanner(float alpha)
{
    const float u = (float)P;
    ImGuiIO& io = ImGui::GetIO();
    ImGui::PushStyleVar(ImGuiStyleVar_Alpha, std::clamp(alpha, 0.0f, 1.0f));
    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, 12 * u), ImGuiCond_Always, ImVec2(0.5f, 0));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 2 * u);
    ImGui::PushStyleColor(ImGuiCol_Border, kSky);
    ImGui::Begin("##menuhint", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_AlwaysAutoResize |
                     ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav);
    ImGui::PopStyleColor();
    ImGui::PopStyleVar();
    ImVec2 p = ImGui::GetCursorScreenPos();
    const float lineH = ImGui::GetTextLineHeight();
    DrawHeart(ImGui::GetWindowDrawList(), ImVec2(p.x, std::floor(p.y + (lineH - 6 * u) * 0.5f)), Col(kSkyDeep));
    ImGui::Dummy(ImVec2(7 * u, lineH));
    ImGui::SameLine();
    ImGui::TextColored(kSkyDeep, "%s", kMenuHint);
    ImGui::End();
    ImGui::PopStyleVar();
}

// 확대 화면 위 메뉴: 오른쪽 가장자리에 세로 패널로 그린다. keepOpen은 닫기 버튼을 누르면 false가 된다.
void DrawOverlayUi(bool& keepOpen)
{
    Settings& s = AppSettings();
    ScalingStatus status = AppGetStatus();
    bool changed = false;
    const float u = (float)P;
    ImGuiIO& io = ImGui::GetIO();
    const float w = std::min(io.DisplaySize.x - 16 * u, 440.0f * u);
    ImGui::SetNextWindowPos(ImVec2(std::floor(io.DisplaySize.x - w - 8 * u), 8 * u));
    ImGui::SetNextWindowSize(ImVec2(w, std::floor(io.DisplaySize.y - 16 * u)));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 2 * u);
    ImGui::PushStyleColor(ImGuiCol_Border, kSky);
    ImGui::Begin("##overlay", nullptr,
                 ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoCollapse |
                     ImGuiWindowFlags_NoSavedSettings);
    ImGui::PopStyleColor();
    ImGui::PopStyleVar();
    if (g_overlayScrollTop) {
        ImGui::SetScrollY(0);
        g_overlayScrollTop = false;
    }

    // 머리말: 이름 + 닫기
    ImGui::PushFont(g_fontTitle);
    ImGui::TextColored(kSky, "Open");
    ImGui::SameLine(0, 0);
    ImGui::TextColored(kSkyDeep, "Scaler");
    ImGui::PopFont();
    const char* closeLabel = "닫기";
    const float closeW = ImGui::CalcTextSize(closeLabel).x + ImGui::GetStyle().FramePadding.x * 2;
    ImGui::SameLine(ImGui::GetWindowContentRegionMax().x - closeW);
    if (ImGui::Button(closeLabel)) keepOpen = false;
    Description("Alt+Shift+M으로 열고 닫아요");
    {
        char help[512];
        snprintf(help, sizeof(help), "%s\n%s", kOverlayHint, kOverlayCaptureNote);
        HelpMarker(help);
    }
    ImGui::Dummy(ImVec2(0, 2 * u));

    // 확대 상태와 중지
    BeginTargetBox("##ovtarget", "확대 중");
    if (status.active) {
        ImGui::Text("%u×%u > %u×%u", status.srcW, status.srcH, status.dstW, status.dstH);
        char fps[64];
        snprintf(fps, sizeof(fps), kFpsFormat, status.outputFps, status.captureFps);
        Description(fps);
        if (HeartButton("확대 중지", kSkyDeep, kSkyLift, kSkyPress)) {
            AppStopScaling();
            keepOpen = false;
        }
    }
    EndBox();

    DrawSettingsBoxes(s, status, changed);
    ImGui::End();
    if (changed) AppSettingsChanged();
}

}  // namespace

// ---------------------------------------------------------------------------
// gui.h
// ---------------------------------------------------------------------------

bool GuiCreate(ID3D11Device* device, ID3D11DeviceContext* context)
{
    g_device = device;
    g_ctx = context;

    HINSTANCE inst = GetModuleHandleW(nullptr);
    WNDCLASSEXW wc = { sizeof(wc) };
    wc.style = CS_CLASSDC;
    wc.lpfnWndProc = WndProc;
    wc.hInstance = inst;
    wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(IDI_APP));
    wc.hIconSm = (HICON)LoadImageW(inst, MAKEINTRESOURCEW(IDI_APP), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON),
                                   GetSystemMetrics(SM_CYSMICON), 0);
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = L"OpenScalerSettings";
    RegisterClassExW(&wc);

    g_hwnd = CreateWindowExW(0, wc.lpszClassName, L"OpenScaler", WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT,
                             100, 100, nullptr, nullptr, inst, nullptr);
    if (!g_hwnd) return false;

    // 창 크기: 픽셀 단위 720 x 484 (배율 P를 곱한다, 100%에서 960 x 645). 대상 창 아래를 두 열로 나눈다.
    UINT dpi = GetDpiForWindow(g_hwnd);
    g_dpiScale = dpi / 96.0f;
    P = PixelScaleFor(g_dpiScale);
    RECT rc = { 0, 0, (LONG)(720 * P), (LONG)(484 * P) };
    AdjustWindowRectExForDpi(&rc, WS_OVERLAPPEDWINDOW, FALSE, 0, dpi);

    // 작업 표시줄을 뺀 화면 가운데에 놓고, 화면보다 크면 높이를 줄인다 (넘치는 내용은 스크롤)
    MONITORINFO mi = { sizeof(mi) };
    GetMonitorInfoW(MonitorFromWindow(g_hwnd, MONITOR_DEFAULTTOPRIMARY), &mi);
    const RECT& work = mi.rcWork;
    int w = std::min<int>(rc.right - rc.left, work.right - work.left);
    int h = std::min<int>(rc.bottom - rc.top, work.bottom - work.top);
    SetWindowPos(g_hwnd, nullptr, work.left + (work.right - work.left - w) / 2, work.top + (work.bottom - work.top - h) / 2,
                 w, h, SWP_NOZORDER);

    // 스왑체인
    ComPtr<IDXGIDevice> dxgiDevice;
    ComPtr<IDXGIAdapter> adapter;
    ComPtr<IDXGIFactory2> factory;
    if (FAILED(device->QueryInterface(IID_PPV_ARGS(&dxgiDevice))) || FAILED(dxgiDevice->GetAdapter(&adapter)) ||
        FAILED(adapter->GetParent(IID_PPV_ARGS(&factory))))
        return false;
    RECT client;
    GetClientRect(g_hwnd, &client);
    DXGI_SWAP_CHAIN_DESC1 scd = {};
    scd.Width = client.right;
    scd.Height = client.bottom;
    scd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    scd.SampleDesc.Count = 1;
    scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    scd.BufferCount = 2;
    scd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    if (FAILED(factory->CreateSwapChainForHwnd(device, g_hwnd, &scd, nullptr, nullptr, &g_swapChain))) return false;
    factory->MakeWindowAssociation(g_hwnd, DXGI_MWA_NO_ALT_ENTER);
    CreateRenderTarget();

    // ImGui
    IMGUI_CHECKVERSION();
    g_mainCtx = ImGui::CreateContext(SharedAtlas());
    ImGui::GetIO().IniFilename = nullptr;  // 창 배치 파일(imgui.ini)을 만들지 않는다
    ApplyScale(g_dpiScale);
    ImGui_ImplWin32_Init(g_hwnd);
    ImGui_ImplDX11_Init(device, context);

    RefreshWindows();
    g_open = true;
    ShowWindow(g_hwnd, SW_SHOWDEFAULT);
    UpdateWindow(g_hwnd);
    return true;
}

void GuiDestroy()
{
    if (!g_hwnd) return;
    GuiOverlayShutdown();
    ImGui::SetCurrentContext(g_mainCtx);
    ImGui_ImplDX11_Shutdown();
    ImGui_ImplWin32_Shutdown();
    ImGui::DestroyContext(g_mainCtx);
    g_mainCtx = nullptr;
    g_logo.Reset();
    g_rtv.Reset();
    g_swapChain.Reset();
    DestroyWindow(g_hwnd);
    g_hwnd = nullptr;
    g_open = false;
}

void GuiRender(bool throttled)
{
    if (!g_open || g_minimized) return;
    auto now = Clock::now();
    if (throttled && now - g_lastRender < std::chrono::milliseconds(100)) return;
    g_lastRender = now;
    ImGui::SetCurrentContext(g_mainCtx);

    if (g_pendingDpi > 0 && g_pendingDpi != g_dpiScale) {
        ApplyScale(g_pendingDpi);
        ImGui_ImplDX11_InvalidateDeviceObjects();  // 다음 NewFrame에서 글꼴 텍스처를 다시 만든다
        g_overlayFontsDirty = true;
    }
    g_pendingDpi = 0;

    ImGui_ImplDX11_NewFrame();
    ImGui_ImplWin32_NewFrame();
    ImGui::NewFrame();
    DrawUi();
    ImGui::Render();

    ID3D11RenderTargetView* rtv = g_rtv.Get();
    const float clear[4] = { 1, 1, 1, 1 };
    g_ctx->OMSetRenderTargets(1, &rtv, nullptr);
    g_ctx->ClearRenderTargetView(rtv, clear);
    ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
    g_ctx->OMSetRenderTargets(0, nullptr, nullptr);  // 창 크기를 바꿀 때 백버퍼를 놓아 줄 수 있게
    g_swapChain->Present(throttled ? 0 : 1, 0);
}

bool GuiIsOpen() { return g_open; }
bool GuiIsVisible() { return g_open && !g_minimized; }
HWND GuiHwnd() { return g_hwnd; }
HWND GuiSelectedWindow() { return g_selected; }

// ---------------------------------------------------------------------------
// 확대 화면 위 메뉴 (모니터가 하나라 설정 창이 확대 화면에 가려질 때)
// ---------------------------------------------------------------------------

int GuiOverlayRender(ID3D11Device* device, ID3D11DeviceContext* context, ID3D11RenderTargetView* rtv, int width, int height,
                     const OverlayView& view)
{
    ImGuiContext* previous = ImGui::GetCurrentContext();
    if (!g_overlayCtx) {
        g_overlayCtx = ImGui::CreateContext(SharedAtlas());
        ImGui::SetCurrentContext(g_overlayCtx);
        ImGui::GetIO().IniFilename = nullptr;
        if (!g_mainCtx) {
            // 설정 창 없이 실행했으면 (--no-gui) 글꼴을 여기서 만든다.
            g_device = device;
            g_ctx = context;
            P = PixelScaleFor(GetDpiForSystem() / 96.0f);
            SetupFonts();
        }
        SetupStyle();
        ImGui::GetStyle().Colors[ImGuiCol_ModalWindowDimBg] = ImVec4(0, 0, 0, 0.45f);
        ImGui_ImplDX11_Init(device, context);
        g_overlayLast = Clock::now();
    } else {
        ImGui::SetCurrentContext(g_overlayCtx);
    }
    if (g_overlayFontsDirty) {
        SetupStyle();
        ImGui::GetStyle().Colors[ImGuiCol_ModalWindowDimBg] = ImVec4(0, 0, 0, 0.45f);
        ImGui_ImplDX11_InvalidateDeviceObjects();
        g_overlayFontsDirty = false;
    }

    ImGuiIO& io = ImGui::GetIO();
    io.DisplaySize = ImVec2((float)width, (float)height);
    const auto now = Clock::now();
    io.DeltaTime = std::max(1e-4f, std::chrono::duration<float>(now - g_overlayLast).count());
    g_overlayLast = now;

    ImGui_ImplDX11_NewFrame();
    ImGui::NewFrame();
    bool keepOpen = true;
    int action = OVERLAY_ACTION_NONE;
    g_inOverlay = true;
    if (view.menu) DrawOverlayUi(keepOpen);
    if (!keepOpen) action = OVERLAY_ACTION_CLOSE_MENU;
    if (view.menuHint > 0) MenuHintBanner(view.menuHint);
    switch (view.prompt) {
    case OVERLAY_PROMPT_ASK_REGION:
        switch (PromptBox("##askregion", kAskRegionTitle, kAskRegionDesc, "예", "아니오")) {
        case 1: action = OVERLAY_ACTION_YES; break;
        case 2: action = OVERLAY_ACTION_NO; break;
        }
        break;
    case OVERLAY_PROMPT_EVERYWHERE:
        switch (PromptBox("##everywhere", kEverywhereTitle, kEverywhereDesc, "직접 지정하기", "닫기")) {
        case 1: action = OVERLAY_ACTION_MANUAL; break;
        case 2: action = OVERLAY_ACTION_DISMISS; break;
        }
        break;
    case OVERLAY_PROMPT_COMPUTING:
        ComputingBanner(view);
        break;
    }
    g_inOverlay = false;
    ImGui::Render();
    context->OMSetRenderTargets(1, &rtv, nullptr);
    ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
    ImGui::SetCurrentContext(previous ? previous : g_mainCtx);
    return action;
}

void GuiOverlayMouse(UINT msg, WPARAM wp, LPARAM lp)
{
    if (!g_overlayCtx) return;
    ImGuiContext* previous = ImGui::GetCurrentContext();
    ImGui::SetCurrentContext(g_overlayCtx);
    ImGuiIO& io = ImGui::GetIO();
    switch (msg) {
    case WM_MOUSEMOVE: io.AddMousePosEvent((float)(short)LOWORD(lp), (float)(short)HIWORD(lp)); break;
    case WM_LBUTTONDOWN: case WM_LBUTTONDBLCLK: io.AddMouseButtonEvent(0, true); break;
    case WM_LBUTTONUP: io.AddMouseButtonEvent(0, false); break;
    case WM_RBUTTONDOWN: case WM_RBUTTONDBLCLK: io.AddMouseButtonEvent(1, true); break;
    case WM_RBUTTONUP: io.AddMouseButtonEvent(1, false); break;
    case WM_MOUSEWHEEL: io.AddMouseWheelEvent(0, (float)GET_WHEEL_DELTA_WPARAM(wp) / WHEEL_DELTA); break;
    case WM_MOUSELEAVE: io.AddMousePosEvent(-FLT_MAX, -FLT_MAX); break;
    }
    ImGui::SetCurrentContext(previous ? previous : g_mainCtx);
}

void GuiOverlayReset()
{
    // 메뉴를 닫을 때 눌린 채로 남은 버튼이 없게 한다.
    if (!g_overlayCtx) return;
    ImGuiContext* previous = ImGui::GetCurrentContext();
    ImGui::SetCurrentContext(g_overlayCtx);
    ImGuiIO& io = ImGui::GetIO();
    io.AddMouseButtonEvent(0, false);
    io.AddMouseButtonEvent(1, false);
    io.AddMousePosEvent(-FLT_MAX, -FLT_MAX);
    g_overlayScrollTop = true;
    ImGui::SetCurrentContext(previous ? previous : g_mainCtx);
}

void GuiOverlayShutdown()
{
    if (!g_overlayCtx) return;
    ImGui::SetCurrentContext(g_overlayCtx);
    ImGui_ImplDX11_Shutdown();
    ImGui::DestroyContext(g_overlayCtx);
    g_overlayCtx = nullptr;
    ImGui::SetCurrentContext(g_mainCtx);
    if (!g_mainCtx && g_atlas) {
        IM_DELETE(g_atlas);
        g_atlas = nullptr;
    }
}
