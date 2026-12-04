#include "still_tracker.h"

#include <algorithm>

static float BoxIou(const StillBox& a, const StillBox& b)
{
    const float ix = std::max(0.0f, std::min(a.x + a.w, b.x + b.w) - std::max(a.x, b.x));
    const float iy = std::max(0.0f, std::min(a.y + a.h, b.y + b.h) - std::max(a.y, b.y));
    const float inter = ix * iy, uni = a.w * a.h + b.w * b.h - inter;
    return uni > 0 ? inter / uni : 0;
}

// a의 넓이 중 boxes가 덮은 비율. 함께 켜진 상자끼리는 거의 겹치지 않으므로 겹친 넓이를 더해 1로 자른다.
float BoxCoverage(const StillBox& a, const std::vector<StillBox>& boxes)
{
    const float area = a.w * a.h;
    if (area <= 0) return 0;
    float inter = 0;
    for (const StillBox& b : boxes) {
        const float ix = std::max(0.0f, std::min(a.x + a.w, b.x + b.w) - std::max(a.x, b.x));
        const float iy = std::max(0.0f, std::min(a.y + a.h, b.y + b.h) - std::max(a.y, b.y));
        inter += ix * iy;
    }
    return std::min(1.0f, inter / area);
}

std::vector<CellRect> GroupStillCells(const std::vector<uint8_t>& mark, const std::vector<uint8_t>& strong, int w, int h)
{
    auto at = [&](const std::vector<uint8_t>& v, int x, int y) { return x >= 0 && y >= 0 && x < w && y < h && v[(size_t)y * w + x]; };
    // 한 칸씩 넓혀 이어진 덩어리로 묶는다 (하트 열처럼 사이가 조금 뜬 UI는 한 덩어리로).
    std::vector<uint8_t> grown((size_t)w * h);
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++)
            for (int dy = -1; dy <= 1; dy++)
                for (int dx = -1; dx <= 1; dx++) if (at(mark, x + dx, y + dy)) grown[(size_t)y * w + x] = 1;
    // 넓힌 만큼 다시 줄여 한두 칸 틈을 메운다 (화면 가장자리 밖은 넓힌 것으로 본다).
    std::vector<uint8_t> closed(mark);
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            bool all = true;
            for (int dy = -1; dy <= 1 && all; dy++)
                for (int dx = -1; dx <= 1 && all; dx++)
                    all = grown[(size_t)std::clamp(y + dy, 0, h - 1) * w + std::clamp(x + dx, 0, w - 1)];
            if (all) closed[(size_t)y * w + x] = 1;
        }

    const int maxArea = (int)(0.15 * w * h);  // 이보다 큰 상자는 UI가 아니라 멈춘 배경으로 본다
    const int maxHole = (int)(0.02 * w * h);  // 이보다 작은 둘러싸인 빈 곳은 UI 안으로 본다 (핫바의 비치는 칸)
    std::vector<CellRect> rects;
    std::vector<int> label((size_t)w * h, -1), stack, cells;
    std::vector<uint8_t> part((size_t)w * h), seen((size_t)w * h);
    for (int start = 0; start < w * h; start++) {
        if (!grown[start] || label[start] >= 0) continue;
        int marks = 0, strongs = 0;
        stack.assign(1, start);
        cells.clear();
        label[start] = 1;
        while (!stack.empty()) {
            const int i = stack.back(), x = i % w, y = i / w;
            stack.pop_back();
            marks += mark[i];
            strongs += strong[i];
            if (closed[i]) cells.push_back(i);
            for (int dy = -1; dy <= 1; dy++)
                for (int dx = -1; dx <= 1; dx++)
                    if (at(grown, x + dx, y + dy) && label[(size_t)(y + dy) * w + x + dx] < 0) {
                        label[(size_t)(y + dy) * w + x + dx] = 1;
                        stack.push_back((y + dy) * w + x + dx);
                    }
        }
        if (marks < 3 || !strongs) continue;  // 너무 작은 덩어리는 우연히 같았던 곳으로 본다

        std::fill(part.begin(), part.end(), (uint8_t)0);
        CellRect box = { w, h, 0, 0 };
        for (int i : cells) {
            part[i] = 1;
            box = { std::min(box.x0, i % w), std::min(box.y0, i / w), std::max(box.x1, i % w + 1), std::max(box.y1, i / w + 1) };
        }
        // 둘러싸인 작은 빈 곳을 메운다.
        std::fill(seen.begin(), seen.end(), (uint8_t)0);
        for (int y0 = box.y0; y0 < box.y1; y0++)
            for (int x0 = box.x0; x0 < box.x1; x0++) {
                if (part[(size_t)y0 * w + x0] || seen[(size_t)y0 * w + x0]) continue;
                bool open = false;
                std::vector<int> hole;
                stack.assign(1, y0 * w + x0);
                seen[(size_t)y0 * w + x0] = 1;
                while (!stack.empty()) {
                    const int i = stack.back(), x = i % w, y = i / w;
                    stack.pop_back();
                    hole.push_back(i);
                    const int nx[4] = { x - 1, x + 1, x, x }, ny[4] = { y, y, y - 1, y + 1 };
                    for (int k = 0; k < 4; k++) {
                        if (nx[k] < box.x0 || ny[k] < box.y0 || nx[k] >= box.x1 || ny[k] >= box.y1) {
                            open = true;
                            continue;
                        }
                        const size_t q = (size_t)ny[k] * w + nx[k];
                        if (part[q] || seen[q]) continue;
                        seen[q] = 1;
                        stack.push_back((int)q);
                    }
                }
                if (!open && (int)hole.size() <= maxHole)
                    for (int i : hole) part[i] = 1;
            }

        // 빈 곳이 많은 상자는 둘로 나누기를 되풀이한다.
        std::vector<CellRect> work = { box };
        while (!work.empty()) {
            const CellRect r = work.back();
            work.pop_back();
            CellRect b = { w, h, 0, 0 };
            int count = 0;
            for (int y = r.y0; y < r.y1; y++)
                for (int x = r.x0; x < r.x1; x++)
                    if (part[(size_t)y * w + x]) {
                        b = { std::min(b.x0, x), std::min(b.y0, y), std::max(b.x1, x + 1), std::max(b.y1, y + 1) };
                        count++;
                    }
            if (count < 3) continue;
            const int bw = b.x1 - b.x0, bh = b.y1 - b.y0, area = bw * bh;
            // 나눈 두 쪽이 저마다 꽉 차거나 비는 줄을 고른다 (넓이 x 찬 비율 x 빈 비율의 합이 가장 작은 줄).
            // 두 상자의 넓이 합으로 고르면 ㄷ자는 어디를 한 번 잘라도 넓이가 줄지 않아 나뉘지 않았다.
            auto mixed = [](double filled, double total) { return total > 0 ? filled * (1 - filled / total) : 0.0; };
            int bestCut = -1;
            bool bestVertical = false;
            double bestMixed = mixed(count, area) * 0.85;
            if (count < 0.65 * area) {
                for (int vertical = 0; vertical < 2; vertical++) {
                    const int n = vertical ? bw : bh, m = vertical ? bh : bw;
                    int before = 0;
                    for (int c = 1; c < n; c++) {
                        for (int k = 0; k < m; k++) before += part[vertical ? (size_t)(b.y0 + k) * w + b.x0 + c - 1 : (size_t)(b.y0 + c - 1) * w + b.x0 + k];
                        const double v = mixed(before, (double)c * m) + mixed(count - before, (double)(n - c) * m);
                        if (v < bestMixed) {
                            bestMixed = v;
                            bestCut = c;
                            bestVertical = vertical != 0;
                        }
                    }
                }
            }
            if (bestCut < 0) {
                if (area <= maxArea && count >= 0.25 * area) rects.push_back(b);  // 드문드문 흩어진 것은 UI로 보지 않는다
                continue;
            }
            CellRect a1 = b, a2 = b;
            if (bestVertical) a1.x1 = a2.x0 = b.x0 + bestCut;
            else a1.y1 = a2.y0 = b.y0 + bestCut;
            work.push_back(a1);
            work.push_back(a2);
        }
    }

    // 나뉘어 찾은 이웃 상자를 합친다 (저장된 상자와 같은 기준).
    for (bool changed = true; changed;) {
        changed = false;
        for (size_t i = 0; i < rects.size() && !changed; i++)
            for (size_t j = i + 1; j < rects.size() && !changed; j++) {
                const CellRect &a = rects[i], &b = rects[j];
                const CellRect m = { std::min(a.x0, b.x0), std::min(a.y0, b.y0), std::max(a.x1, b.x1), std::max(a.y1, b.y1) };
                const int inter = std::max(0, std::min(a.x1, b.x1) - std::max(a.x0, b.x0)) * std::max(0, std::min(a.y1, b.y1) - std::max(a.y0, b.y0));
                const int area = (m.x1 - m.x0) * (m.y1 - m.y0);
                const int covered = (a.x1 - a.x0) * (a.y1 - a.y0) + (b.x1 - b.x0) * (b.y1 - b.y0) - inter;
                if (area > maxArea || covered < kStillBoxFill * area) continue;
                rects[i] = m;
                rects.erase(rects.begin() + j);
                changed = true;
            }
    }
    return rects;
}

void StillTracker::Begin(const std::vector<StillBox>& saved)
{
    *this = StillTracker();
    m_begun = true;
    m_saved = saved;
    for (const StillBox& b : saved) {
        Item item;
        item.box = item.base = b;
        m_items.push_back(item);
    }
}

void StillTracker::SetGrid(int w, int h, int regionX, int regionY, int regionW, int regionH, int fullW, int fullH)
{
    if (w == m_w && h == m_h && regionX == m_regionX && regionY == m_regionY && regionW == m_regionW && regionH == m_regionH &&
        fullW == m_fullW && fullH == m_fullH) return;
    m_w = w;
    m_h = h;
    m_regionX = regionX;
    m_regionY = regionY;
    m_regionW = regionW;
    m_regionH = regionH;
    m_fullW = fullW;
    m_fullH = fullH;
    m_mark.assign((size_t)w * h, 0);
    m_quiet.assign((size_t)w * h, 0.0f);
    m_last.clear();
    m_live = false;
    m_wideTime = 0;
    for (Item& item : m_items) {
        item.state = WAITING;
        item.cells = CellsOf(item.box);
        item.look.clear();
        item.misses.clear();
        item.marks.clear();
    }
}

CellRect StillTracker::CellsOf(const StillBox& b) const
{
    const float ex = 0.01f;  // 묶음 경계에 딱 맞는 상자가 반올림 오차로 한 칸 넓어지지 않게
    CellRect r;
    r.x0 = std::clamp((int)std::floor((b.x * m_fullW - m_regionX) / 8 + ex), 0, m_w);
    r.y0 = std::clamp((int)std::floor((b.y * m_fullH - m_regionY) / 8 + ex), 0, m_h);
    r.x1 = std::clamp((int)std::ceil(((b.x + b.w) * m_fullW - m_regionX) / 8 - ex), r.x0, m_w);
    r.y1 = std::clamp((int)std::ceil(((b.y + b.h) * m_fullH - m_regionY) / 8 - ex), r.y0, m_h);
    return r;
}

std::vector<StillBox> StillTracker::ActiveBoxes() const
{
    std::vector<StillBox> out;
    for (const Item& item : m_items)
        if (item.state == ACTIVE) out.push_back(item.box);
    return out;
}

std::vector<uint8_t> StillTracker::ActiveCells() const
{
    std::vector<uint8_t> out((size_t)m_w * m_h, 0);
    for (const Item& item : m_items)
        if (item.state == ACTIVE)
            for (int y = item.cells.y0; y < item.cells.y1; y++)
                for (int x = item.cells.x0; x < item.cells.x1; x++) out[(size_t)y * m_w + x] = 1;
    return out;
}

void StillTracker::Layout(Item& item, const StillBox& box, bool learn)
{
    const CellRect old = item.cells, r = CellsOf(box);
    const std::vector<uint32_t> look = std::move(item.look);
    item.box = box;
    item.cells = r;
    const int w = r.x1 - r.x0, h = r.y1 - r.y0, ow = old.x1 - old.x0;
    item.look.assign((size_t)w * h * kSamples, 0);
    item.misses.assign(item.look.size(), 0);
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++)
            for (int k = 0; k < kSamples; k++) {
                uint32_t& out = item.look[((size_t)y * w + x) * kSamples + k];
                const int gx = r.x0 + x, gy = r.y0 + y;
                if (!look.empty() && gx >= old.x0 && gx < old.x1 && gy >= old.y0 && gy < old.y1)
                    out = look[((size_t)(gy - old.y0) * ow + gx - old.x0) * kSamples + k];
                if (out || !learn || m_last.empty()) continue;
                const uint32_t s = m_last[((size_t)gy * m_w + gx) * kSamples + k];
                if ((s & kTextured) && (int)((s >> 23) & 0xFF) >= m_steady) out = (s & kColorMask) | kLookValid;
            }
}

void StillTracker::Activate(Item& item)
{
    item.state = ACTIVE;
    const int w = item.cells.x1 - item.cells.x0;
    if (!item.marks.empty())
        for (size_t i = 0; i < item.marks.size(); i++)
            m_mark[(size_t)(item.cells.y0 + (int)i / w) * m_w + item.cells.x0 + (int)i % w] |= item.marks[i];
    item.marks.clear();
    m_changes.push_back({ item.box, true });
}

void StillTracker::Rest(Item& item)
{
    item.state = AWAY;
    const std::vector<uint8_t> others = ActiveCells();  // 함께 켜진 다른 상자의 표시는 남긴다
    item.marks.clear();
    for (int y = item.cells.y0; y < item.cells.y1; y++)
        for (int x = item.cells.x0; x < item.cells.x1; x++) {
            const size_t i = (size_t)y * m_w + x;
            item.marks.push_back(m_mark[i]);
            if (others[i]) continue;
            m_mark[i] = 0;
            m_quiet[i] = 0;
        }
    m_changes.push_back({ item.box, false });
}

void StillTracker::Check(const uint32_t* samples, size_t rowPitch, int pairs, double elapsed)
{
    if (!m_w || !m_h) return;
    const size_t rowSize = (size_t)m_w * kSamples;
    m_last.resize(rowSize * m_h);
    for (int y = 0; y < m_h; y++) std::copy_n(samples + (size_t)y * rowPitch, rowSize, m_last.begin() + y * rowSize);
    if (pairs > 0 && elapsed > 0) m_steady = std::clamp((int)std::lround(pairs / elapsed), 12, 200);
    auto countOf = [](uint32_t s) { return (int)((s >> 23) & 0xFF); };

    // 무늬가 있는 곳 중 최근 1초 안에 바뀐 곳이 그대로인 곳보다 많으면 화면이 살아 있다고 본다.
    // 멈춘 화면에서는 모든 것이 그대로라 UI인지 가릴 수 없다.
    size_t changed = 0, steady = 0;
    for (uint32_t s : m_last)
        if (s & kTextured) (countOf(s) < m_steady ? changed : steady)++;
    m_live = pairs > 0 && changed >= m_last.size() / 20 && changed > steady;

    // UI 안쪽을 찾는 데 쓸, 화면의 넓은 부분이 바뀌고 있던 시간. 느린 배경 영상은 잠깐씩 멈추므로 5초마다가 아니라 여기서 잰다.
    int quietCells = 0, liveCells = 0;
    for (size_t i = 0; i < m_mark.size(); i++) {
        bool kept = false, moved = false;
        for (int k = 0; k < kSamples; k++) {
            const uint32_t s = m_last[i * kSamples + k];
            if (s & kTextured) (countOf(s) >= 192 ? kept : moved) = true;
        }
        if (kept) quietCells++;
        else if (moved) liveCells++;
    }
    if (pairs > 0 && liveCells >= (int)m_mark.size() / 10 && liveCells > quietCells) m_wideTime += elapsed;

    // 켜진 상자 밖에서 통째로 바뀐 묶음은 지금까지의 표시를 버린다 (이전 화면의 UI가 남지 않게).
    const std::vector<uint8_t> active = ActiveCells();
    for (size_t i = 0; i < m_mark.size(); i++) {
        if (active[i]) continue;
        int broken = 0;
        for (int k = 0; k < kSamples; k++) broken += countOf(m_last[i * kSamples + k]) < std::min(pairs, 255);
        if (broken >= 3) {
            m_mark[i] = 0;
            m_quiet[i] = 0;
        }
    }

    auto same = [](uint32_t a, uint32_t b) {
        for (int c = 0; c < 21; c += 7)
            if (std::abs((int)((a >> c) & 127) - (int)((b >> c) & 127)) > 3) return false;
        return true;
    };
    const float aspect = (float)m_fullW / (float)m_fullH;
    // 쉬게 할 상자를 먼저 정하고, 켤 상자를 고른다.
    for (int pass = 0; pass < 2; pass++)
        for (Item& item : m_items) {
            if ((item.state == ACTIVE) != (pass == 0)) continue;
            const int w = item.cells.x1 - item.cells.x0, h = item.cells.y1 - item.cells.y0;
            if (w <= 0 || h <= 0) continue;
            int known = 0, match = 0, textured = 0, evidence = 0;
            // 긴 쪽을 넷으로 나눈 구간마다의 무늬와 그중 그대로인 수. 다른 화면의 UI가 상자 한쪽에만 걸친 것을 가린다.
            const int longSide = std::max(w, h), parts = longSide >= 8 ? 4 : 1;
            int partTextured[4] = {}, partStill[4] = {};
            for (int y = 0; y < h; y++)
                for (int x = 0; x < w; x++)
                    for (int k = 0; k < kSamples; k++) {
                        const uint32_t s = m_last[((size_t)(item.cells.y0 + y) * m_w + item.cells.x0 + x) * kSamples + k];
                        const uint32_t ref = item.look.empty() ? 0 : item.look[((size_t)y * w + x) * kSamples + k];
                        if (ref) {
                            known++;
                            match += same(ref, s);
                        }
                        if (s & kTextured) {
                            const int part = (w >= h ? x : y) * parts / longSide;
                            textured++;
                            partTextured[part]++;
                            partStill[part] += countOf(s) >= m_steady;
                            evidence += (s & kEvidence) != 0;
                        }
                    }
            if (item.state == ACTIVE) {
                // 기억한 픽셀이 거의 없는 작은 상자는 무늬가 그대로인지로 본다.
                const int still = partStill[0] + partStill[1] + partStill[2] + partStill[3];
                if (known >= 4 ? match * 2 < known : still * 2 <= textured) {
                    Rest(item);
                    continue;
                }
                // UI의 내용이 바뀌면 (고른 칸, 줄어든 체력) 따라 기억한다. 화면 전체가 멈춘 동안에는 비치는 배경까지
                // 기억하게 되므로 둘레가 움직일 때만 한다. 오래 다른 픽셀은 잊는다.
                for (int y = 0; y < h && pairs > 0; y++)
                    for (int x = 0; x < w; x++)
                        for (int k = 0; k < kSamples; k++) {
                            const size_t i = ((size_t)y * w + x) * kSamples + k;
                            const uint32_t s = m_last[((size_t)(item.cells.y0 + y) * m_w + item.cells.x0 + x) * kSamples + k];
                            if ((s & kTextured) && countOf(s) >= std::min(2 * m_steady, 250) && (m_live || (s & kEvidence))) {
                                item.look[i] = (s & kColorMask) | kLookValid;
                                item.misses[i] = 0;
                            } else if (item.look[i]) {
                                item.misses[i] = same(item.look[i], s) ? 0 : (uint8_t)(item.misses[i] + 1);
                                if (item.misses[i] >= 20) item.look[i] = item.misses[i] = 0;
                            }
                        }
            } else if (known >= 4) {
                if (item.state == AWAY && match * 10 >= known * 7) Activate(item);
            } else if (StillBoxFits(item.box, aspect) && (m_live || evidence * 10 >= textured) &&
                       BoxCoverage(item.box, ActiveBoxes()) < kStillBoxCover) {
                bool filled = true;
                for (int i = 0; i < parts; i++)
                    filled &= partTextured[i] * 10 * parts >= w * h * kSamples && partStill[i] * 2 >= partTextured[i];
                if (!filled) continue;
                // 저장된 상자: 안쪽 무늬가 상자 전체에서 그대로인데 화면이 살아 있거나 둘레가 움직인 증거가 있으면 그 UI가 있는 것이다.
                Layout(item, item.box, true);
                Activate(item);
            }
        }
}

void StillTracker::Find(const float* data, size_t rowPitch, double elapsed)
{
    if (!m_w || !m_h) return;
    double moving = 0;
    for (int y = 0; y < m_h; y++)
        for (int x = 0; x < m_w; x++) moving += data[(size_t)y * rowPitch + x * 4 + 1];
    moving /= (double)m_w * m_h;
    // 화면의 10% 넘게 움직였으면 움직인 시간으로 센다 (리듬게임은 레인만 움직여 평균이 낮다).
    const double moved = std::min(1.0, moving * 10.0) * elapsed;
    m_moving += moved;
    for (Item& item : m_items)
        if (item.state == ACTIVE) item.moved += moved;

    // 고정 UI 증거는 바로 옆이 움직이는 픽셀에만 쌓여 UI 가장자리만 잡힌다. 둘레도 UI인 안쪽은 화면의 넓은 부분이 움직이는데도
    // 그대로였던 시간으로 가린다. 무늬가 있는 곳 중 바뀐 곳이 그대로인 곳보다 많을 때만 센다 (정지 배경은 UI와 가릴 수 없다).
    // 움직임 벡터로 보면 느리게 움직이는 배경 영상(DJMAX)이 7~22%만 움직인 것으로 나와 쓰지 못했다.
    const float wide = (float)std::min(std::exchange(m_wideTime, 0.0), elapsed);
    std::vector<uint8_t> strong(m_mark.size()), mark(m_mark.size());
    for (int y = 0; y < m_h; y++)
        for (int x = 0; x < m_w; x++) {
            const size_t i = (size_t)y * m_w + x;
            const float* v = data + (size_t)y * rowPitch + x * 4;
            if (v[0] >= 0.25f) m_mark[i] |= 1;
            if (v[2] < 0.1f) m_quiet[i] = 0;
            else m_quiet[i] += wide;
            if (m_quiet[i] >= 6.0f) m_mark[i] |= 2;
            strong[i] = m_mark[i] & 1;
            mark[i] = m_mark[i] != 0;
        }

    // 화면이 거의 멈춰 있던 동안에는 새로 안 것이 없다 (이전 화면에서 남은 표시로 상자를 만들지 않게).
    if (moved < 0.1 * elapsed) return;

    const float aspect = (float)m_fullW / (float)m_fullH;
    std::vector<uint8_t> used(m_items.size(), 0);
    for (const CellRect& r : GroupStillCells(mark, strong, m_w, m_h)) {
        StillBox f;
        const float px0 = (float)(m_regionX + r.x0 * 8), py0 = (float)(m_regionY + r.y0 * 8);
        const float px1 = (float)(m_regionX + std::min(r.x1 * 8, m_regionW)), py1 = (float)(m_regionY + std::min(r.y1 * 8, m_regionH));
        f.x = px0 / m_fullW;
        f.y = py0 / m_fullH;
        f.w = (px1 - px0) / m_fullW;
        f.h = (py1 - py0) / m_fullH;
        f.aspect = aspect;

        // 같은 자리의 상자를 찾는다. 지금 켜진 상자를 먼저 본다.
        int best = -1;
        float bestIou = 0;
        std::vector<size_t> inside;  // 찾은 상자가 품은 켜진 상자
        for (size_t i = 0; i < m_items.size(); i++) {
            if (used[i]) continue;
            const Item& item = m_items[i];
            if (item.state == ACTIVE && BoxCoverage(item.box, { f }) >= 0.7f) inside.push_back(i);
            const float iou = BoxIou(item.box, f);
            if (iou < 0.4f) continue;
            const float rank = iou + (item.state == ACTIVE ? 1.0f : 0.0f);
            if (rank > bestIou) {
                bestIou = rank;
                best = (int)i;
            }
        }
        if (inside.size() > 1 || (inside.size() == 1 && best < 0)) {
            // UI의 일부만 잡혀 있던 상자들을 품은 상자로 바꾼다. 확신도는 그 상자들이 차지한 넓이만큼만 이어받아,
            // 한 번 잘못 찾은 큰 상자가 높은 확신도로 남지 않게 한다.
            Item item;
            float carried = 0;
            for (size_t i : inside) {
                carried += m_items[i].base.confidence * m_items[i].box.w * m_items[i].box.h / (f.w * f.h);
            }
            item.moved = kSeenSeconds;
            f.confidence = std::round(carried);
            item.base = f;
            for (size_t k = inside.size(); k-- > 0;) {
                m_items.erase(m_items.begin() + inside[k]);
                used.erase(used.begin() + inside[k]);
            }
            Layout(item, f, true);
            Activate(item);
            m_items.push_back(std::move(item));
            used.push_back(1);
        } else if (best >= 0) {
            // 확신도가 높을수록 저장된 위치를 믿는다. 해상도나 UI 배율이 바뀌어 조금 어긋났으면 점점 옮겨 간다.
            Item& item = m_items[best];
            used[best] = 1;
            const StillBox& b = item.base;
            const float wb = b.confidence / (b.confidence + 1.0f);
            StillBox m = f;
            m.x = b.x * wb + f.x * (1 - wb);
            m.y = b.y * wb + f.y * (1 - wb);
            m.w = b.w * wb + f.w * (1 - wb);
            m.h = b.h * wb + f.h * (1 - wb);
            m.confidence = b.confidence;
            if (item.state != ACTIVE) {  // 같은 자리에 다른 생김새로 있다 (밝기나 스킨이 바뀐 UI)
                item.look.clear();
                item.marks.clear();
            }
            Layout(item, m, true);
            item.moved = std::max(item.moved, kSeenSeconds);
            if (item.state != ACTIVE) Activate(item);
        } else if (BoxCoverage(f, ActiveBoxes()) < kStillBoxCover && m_items.size() < 48) {
            Item item;
            item.base = f;
            item.moved = kSeenSeconds;
            Layout(item, f, true);
            Activate(item);
            m_items.push_back(std::move(item));
            used.push_back(1);
        }
    }
}

std::vector<StillBox> StillTracker::Result() const
{
    // 화면이 거의 움직이지 않았으면 고정인지 가릴 수 없으므로 시작할 때 그대로 둔다.
    if (m_moving < kStillBoxMinMoving) return m_saved;
    std::vector<StillBox> out;
    for (const Item& item : m_items) {
        StillBox b = item.Seen() ? item.box : item.base;
        b.confidence = std::min(item.base.confidence + (item.Seen() ? 1.0f : -1.0f), kStillBoxMaxConfidence);
        if (b.confidence > 0) out.push_back(b);
    }
    std::stable_sort(out.begin(), out.end(), [](const StillBox& a, const StillBox& b) {
        return a.confidence != b.confidence ? a.confidence > b.confidence : a.w * a.h > b.w * b.h;
    });
    if (out.size() > (size_t)kStillBoxMax) out.resize(kStillBoxMax);
    return out;
}
