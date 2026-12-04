#pragma once

// 고정 UI 상자: 체력이나 핫바처럼 화면이 움직여도 같은 자리에 그대로 있는 UI를 찾고, 지금 화면에 그 UI가 있는지 가린다.
// GPU가 낸 작은 격자만 받아 CPU에서 판단한다. 상자의 위치, 크기, 확신도만 프로필에 저장하고 화면은 저장하지 않는다.

#include <cmath>
#include <cstdint>
#include <utility>
#include <vector>

// 위치와 크기는 게임 화면 크기에 대한 비율(0~1). 다른 사람의 데이터를 받거나 해상도, UI 배율이 바뀌어도
// 다음 확대에서 다시 확인해 맞는 상자는 확신도가 오르고, 확인되지 않는 상자는 줄다가 지워진다.
struct StillBox {
    float x = 0, y = 0, w = 0, h = 0;
    float confidence = 0;  // 확인된 확대 횟수 (확인되지 않은 확대마다 1씩 줄고 0이 되면 지운다)
    float aspect = 0;      // 마지막으로 확인했을 때의 게임 화면 가로/세로 비율 (다르면 시작할 때 쓰지 않는다)
};
constexpr int kStillBoxMax = 16;
constexpr float kStillBoxMaxConfidence = 8.0f;
constexpr float kStillBoxCover = 0.5f;       // 상자 넓이의 이만큼이 다른 쪽 상자들로 덮이면 같은 자리로 본다
constexpr float kStillBoxFill = 0.75f;       // 두 상자를 하나로 합쳤을 때 이만큼이 원래 상자들로 차면 합친다 (핫바가 나뉜 것)
constexpr double kStillBoxMinMoving = 20.0;  // 화면이 이만큼(초) 움직인 확대에서만 상자를 저장하거나 줄인다
constexpr double kStillCheckPeriod = 0.5;    // 지금 화면에 상자의 UI가 있는지 확인하는 간격 (초)

float BoxCoverage(const StillBox& a, const std::vector<StillBox>& boxes);  // a의 넓이 중 boxes가 덮은 비율
inline bool StillBoxFits(const StillBox& b, float aspect) { return std::abs(b.aspect - aspect) <= 0.02f * aspect; }  // 화면 비율이 같아 처음부터 쓰는 상자인지

// 8x8 픽셀 묶음의 표시를 상자로 묶는다 (x1, y1은 포함하지 않음). strong: 고정 UI 증거가 있는 묶음, mark: strong과 UI 안쪽 묶음.
// 이어진 덩어리에 strong이 하나는 있어야 하고, ㄷ자처럼 안이 빈 덩어리는 빈 곳을 덮지 않게 여러 상자로 나눈다.
struct CellRect { int x0, y0, x1, y1; };
std::vector<CellRect> GroupStillCells(const std::vector<uint8_t>& mark, const std::vector<uint8_t>& strong, int w, int h);

// 확대 한 번 동안 상자를 좇는다. 상자마다 그 UI의 생김새(묶음마다 픽셀 네 개의 색)를 메모리에만 기억해 두고,
// 지금 화면과 다르면 쉬게 했다가 다시 같아지면 켠다. 화면이 여러 개인 게임(곡 선택, 연주, 결과)에서 저마다의 상자만 쓰게 된다.
class StillTracker {
public:
    static constexpr double kSeenSeconds = 8.0;
    enum State {
        WAITING,  // 저장된 상자인데 이번 확대에서 아직 보지 못했다
        ACTIVE,   // 지금 화면에 있다
        AWAY,     // 이번 확대에서 봤지만 지금 화면에는 없다
    };
    struct Item {
        StillBox box;          // 지금 위치. 확신도는 저장된 값 (새 상자는 0)
        StillBox base;         // 저장돼 있던 위치 (여러 번 확인해도 여기서부터 한 번만 옮긴다)
        State state = WAITING;
        double moved = 0;      // 켜진 채로 화면이 움직인 시간 (초). 증거로 찾은 상자는 이미 그만큼 본 것으로 친다
        CellRect cells = {};   // 상자가 덮은 묶음
        std::vector<uint32_t> look;   // 묶음마다 네 픽셀의 생김새 (kLookValid가 없으면 기억한 것이 없음)
        std::vector<uint8_t> misses;  // 이어서 달랐던 확인 횟수
        std::vector<uint8_t> marks;   // 쉬게 할 때 남긴 묶음 표시 (1: 증거, 2: 안쪽)
        bool Seen() const { return moved >= kSeenSeconds; }  // 이번 확대에서 확인된 상자
    };
    // 고정 UI 증거를 채우거나(켠 상자) 지울(쉬게 한 상자) 곳
    struct Change { StillBox box; bool on; };

    // 묶음마다 네 픽셀의 표본 (CSStillSample): 색 7비트씩, 무늬 있음, 고정 UI 증거 192 이상, 이어서 같았던 쌍의 수
    static constexpr int kSamples = 4;
    static constexpr uint32_t kColorMask = 0x1FFFFF, kTextured = 1u << 21, kEvidence = 1u << 22, kLookValid = 1u << 31;

    bool Begun() const { return m_begun; }
    void Begin(const std::vector<StillBox>& saved);
    // 격자 크기와 프레임 생성 영역. 바뀌면 생김새와 표시를 버리고 다시 확인한다.
    void SetGrid(int w, int h, int regionX, int regionY, int regionW, int regionH, int fullW, int fullH);

    // 0.5초마다: 상자의 UI가 지금 화면에 있는지 본다. pairs: 지난 확인 뒤 받은 게임 프레임 쌍의 수
    void Check(const uint32_t* samples, size_t rowPitch, int pairs, double elapsed);
    // 5초마다: 고정 UI를 찾아 상자로 묶는다. data: CSStillGrid의 값 네 개씩
    void Find(const float* data, size_t rowPitch, double elapsed);
    std::vector<Change> TakeChanges() { return std::exchange(m_changes, {}); }

    std::vector<StillBox> Result() const;  // 프로필에 저장할 상자
    const std::vector<Item>& Items() const { return m_items; }
    double MovingSeconds() const { return m_moving; }
    const std::vector<uint8_t>& Marks() const { return m_mark; }  // 묶음마다 0 없음, 1 증거, 2 안쪽, 3 둘 다 (시험용)
    int GridW() const { return m_w; }

private:
    CellRect CellsOf(const StillBox& b) const;
    void Layout(Item& item, const StillBox& box, bool learn);  // 상자를 옮기고 생김새를 새 자리에 맞춘다
    void Activate(Item& item);
    void Rest(Item& item);
    std::vector<StillBox> ActiveBoxes() const;
    std::vector<uint8_t> ActiveCells() const;

    bool m_begun = false;
    std::vector<StillBox> m_saved;  // 확대를 시작할 때의 상자
    std::vector<Item> m_items;
    std::vector<Change> m_changes;
    double m_moving = 0;            // 이번 확대에서 화면이 움직인 시간 (초, 움직인 비율을 곱해 쌓음)
    int m_w = 0, m_h = 0, m_regionX = 0, m_regionY = 0, m_regionW = 0, m_regionH = 0, m_fullW = 0, m_fullH = 0;
    std::vector<uint8_t> m_mark;
    std::vector<float> m_quiet;     // 묶음마다 화면의 넓은 부분이 바뀌는 동안 이어서 그대로였던 시간 (초)
    double m_wideTime = 0;          // 마지막으로 상자를 찾은 뒤 화면의 넓은 부분이 바뀌고 있던 시간 (초)
    std::vector<uint32_t> m_last;   // 마지막 표본
    int m_steady = 255;             // 1초 동안 그대로였다고 볼 쌍의 수
    bool m_live = false;            // 마지막 확인에서 무늬가 있는 곳 중 바뀐 곳이 그대로인 곳보다 많았다
};
