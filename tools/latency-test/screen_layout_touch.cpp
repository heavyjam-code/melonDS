// From the repository root, build and run without Qt, Vulkan or a window:
// g++ -std=c++17 -Isrc/frontend -Isrc/frontend/qt_sdl tools/latency-test/screen_layout_touch.cpp src/frontend/ScreenLayout.cpp -o screen-layout-touch
// Run screen-layout-touch (screen-layout-touch.exe on Windows).

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>

#include "ScreenLayout.h"
#include "VulkanPresenter.h"

namespace
{
constexpr int Width = 256;
constexpr int Height = 192;
constexpr double TouchEpsilon = 0.0005;

struct Point
{
    double x, y;
};

struct Screens
{
    float matrices[kMaxScreenTransforms][6];
    int kinds[kMaxScreenTransforms];
    int count;
};

void Check(bool result, const char* description)
{
    if (!result)
    {
        std::fprintf(stderr, "%s\n", description);
        std::exit(EXIT_FAILURE);
    }
}

Screens GetScreens(ScreenLayout& layout)
{
    Screens screens {};
    screens.count = layout.GetScreenTransforms(screens.matrices[0], screens.kinds);
    return screens;
}

// ScreenPanelNative::setupScreenLayout passes this affine matrix to QTransform.
// Mouse, tablet and touch handlers on the shared ScreenPanel use logical points.
Point LogicalPoint(const float* m, Point guest)
{
    return {guest.x * m[0] + guest.y * m[2] + m[4], guest.x * m[1] + guest.y * m[3] + m[5]};
}

// Model the projection in ScreenPanelVulkan::refreshScene and VulkanPresenter.vert.
// A positive-height viewport transforms the resulting clip coordinate back to pixels.
Point PhysicalPoint(const float* m, Point guest, int width, int height, float ratio)
{
    VulkanPresenter::Layer layer {};
    for (int i = 0; i < 6; ++i)
        layer.transform[i] = m[i] * ratio;

    const auto& v = layer.transform;
    const float px = float(guest.x) * v[0] + float(guest.y) * v[2] + v[4];
    const float py = float(guest.x) * v[1] + float(guest.y) * v[3] + v[5];
    const float viewportWidth = float(std::lround(width * double(ratio)));
    const float viewportHeight = float(std::lround(height * double(ratio)));
    const float clipX = px * (2.f / viewportWidth) - 1.f;
    const float clipY = py * (2.f / viewportHeight) - 1.f;
    return {(clipX + 1.f) * viewportWidth / 2.f, (clipY + 1.f) * viewportHeight / 2.f};
}

// Independently invert the displayed screen matrix. GetTouchCoords instead
// constructs its inverse from each layout step, and tracks the hybrid hit pane.
Point GuestPoint(const float* m, int x, int y)
{
    const double determinant = double(m[0]) * m[3] - double(m[1]) * m[2];
    Check(std::abs(determinant) > TouchEpsilon, "Degenerate screen transform");
    const double dx = x - double(m[4]);
    const double dy = y - double(m[5]);
    return {(dx * m[3] - dy * m[2]) / determinant, (dy * m[0] - dx * m[1]) / determinant};
}

bool Inside(Point guest)
{
    return guest.x >= 0 && guest.x < Width && guest.y >= 0 && guest.y < Height;
}

bool PixelMatches(double guest, int returned, int extent)
{
    // Allow either adjacent pixel when the float transform falls on an integer edge.
    return returned >= 0 && returned < extent
        && returned <= guest + TouchEpsilon && guest <= returned + 1 + TouchEpsilon;
}

void CheckTouch(ScreenLayout& layout, const float* m, int x, int y, bool clamp)
{
    Point expected = GuestPoint(m, x, y);
    Check(clamp || Inside(expected), "Interior test point falls outside its touchscreen");
    Check(layout.GetTouchCoords(x, y, clamp), "Touch point was rejected");
    expected.x = std::clamp(expected.x, 0., double(Width - 1));
    expected.y = std::clamp(expected.y, 0., double(Height - 1));
    Check(PixelMatches(expected.x, x, Width) && PixelMatches(expected.y, y, Height),
          "Touch pixel does not match inverse of displayed transform");
}

void RejectTouch(ScreenLayout& layout, int x, int y, bool clamp = false)
{
    const int originalX = x;
    const int originalY = y;
    Check(!layout.GetTouchCoords(x, y, clamp) && x == originalX && y == originalY,
          "Touch rejection accepted or changed the coordinates");
}

void CheckNativeAnchors()
{
    for (int r = screenRot_0Deg; r < screenRot_MAX; ++r)
    {
        for (bool swap : {false, true})
        {
            ScreenLayout layout;
            const bool sideways = r % 2 != 0;
            layout.Setup(sideways ? 432 : 320, sideways ? 320 : 432, screenLayout_Natural,
                         ScreenRotation(r), screenSizing_Even, 16, true, swap, 1.f, 1.f);
            const auto screens = GetScreens(layout);
            Check(screens.count == 2, "Natural layout should expose two screens");
            for (int plane = 0; plane < 2; ++plane)
            {
                const Point guest {29, 133};
                const double x = guest.x;
                const double y = guest.y + ((plane == 1) != swap ? 208 : 0);
                const Point expected[] = {{32 + x, 16 + y}, {416 - y, 32 + x},
                                          {288 - x, 416 - y}, {16 + y, 288 - x}};
                const Point host = LogicalPoint(screens.matrices[plane], guest);
                Check(screens.kinds[plane] == plane && host.x == expected[r].x && host.y == expected[r].y,
                      "Natural layout rotated or routed a screen to the wrong location");
                if (plane == 1)
                {
                    int x = int(host.x), y = int(host.y);
                    Check(layout.GetTouchCoords(x, y, false) && x == int(guest.x) && y == int(guest.y),
                          "Natural layout did not map an exact touch anchor back to the guest pixel");
                }
                else
                    RejectTouch(layout, int(host.x), int(host.y));
            }
        }
    }

    ScreenLayout layout;
    layout.Setup(320, 432, screenLayout_Natural, screenRot_0Deg, screenSizing_Even, 16, true, false, 1.f, 1.f);
    const int outside[][4] = {{100, 215, 68, 0}, {1, 310, 0, 86}, {318, 431, 255, 191}, {90, 30, 58, 0}};
    for (auto [hostX, hostY, guestX, guestY] : outside)
    {
        int x = hostX, y = hostY;
        RejectTouch(layout, x, y);
        Check(layout.GetTouchCoords(x, y, true) && x == guestX && y == guestY,
              "Touch drag outside the screen did not clamp to the expected guest edge");
    }

    int x = 287, y = 415;
    Check(layout.GetTouchCoords(x, y, false) && x == 255 && y == 191, "Last touch pixel should be included");
    RejectTouch(layout, 288, 415);
    RejectTouch(layout, 287, 416);
    RejectTouch(layout, 31, 224);
    RejectTouch(layout, 32, 223);
}

void CheckLayout(int width, int height, ScreenLayoutType type, ScreenRotation rotation,
                 ScreenSizing sizing, bool swap, bool integer)
{
    ScreenLayout layout;
    layout.Setup(width, height, type, rotation, sizing, 17, integer, swap, 1.25f, 1.5f);
    const auto screens = GetScreens(layout);
    const bool hybrid = type == screenLayout_Hybrid;
    const bool single = sizing == screenSizing_TopOnly || sizing == screenSizing_BotOnly;
    Check(screens.count == (hybrid ? 3 : single ? 1 : 2), "Incorrect number of displayed panes");
    if (hybrid)
        Check(screens.kinds[2] == int(swap), "Hybrid pane uses the wrong screen plane");
    if (type == screenLayout_HorizontalBottomAligned && !single)
    {
        auto bottomEdge = [&](int plane) {
            const float* m = screens.matrices[plane];
            return std::max({LogicalPoint(m, {0, 0}).y, LogicalPoint(m, {Width, 0}).y,
                             LogicalPoint(m, {0, Height}).y, LogicalPoint(m, {Width, Height}).y});
        };
        Check(std::abs(bottomEdge(0) - bottomEdge(1)) < TouchEpsilon, "Screen lower edges are not aligned");
    }

    if (hybrid && swap)
        RejectTouch(layout, 0, 0, true); // A hybrid drag needs a starting pane.

    for (int pane = 0; pane < screens.count; ++pane)
    {
        const float* m = screens.matrices[pane];
        for (Point guest : {Point {11.25, 22.75}, Point {82.5, 35.25}, Point {244.6, 176.4}})
        {
            const Point logical = LogicalPoint(m, guest);
            const int x = int(logical.x);
            const int y = int(logical.y);
            for (float ratio : {1.f, 1.25f, 1.5f, 1.75f, 2.f})
            {
                const Point physical = PhysicalPoint(m, guest, width, height, ratio);
                Check(std::abs(physical.x / ratio - logical.x) < TouchEpsilon
                      && std::abs(physical.y / ratio - logical.y) < TouchEpsilon,
                      "Vulkan physical projection disagrees with the native logical position");
                // Compare the hit on the physical pixel's center after the panel's
                // device-to-logical scale and the shared integer event conversion.
                const int hitX = int((std::floor(physical.x) + .5) / ratio);
                const int hitY = int((std::floor(physical.y) + .5) / ratio);
                if (screens.kinds[pane] == 1)
                    CheckTouch(layout, m, hitX, hitY, false);
                else
                    RejectTouch(layout, hitX, hitY);
            }
            if (screens.kinds[pane] == 1)
                CheckTouch(layout, m, x, y, false);
            else
                RejectTouch(layout, x, y);
        }
    }

    RejectTouch(layout, -31, -47);
    if (!hybrid && sizing == screenSizing_TopOnly)
        RejectTouch(layout, -31, -47, true);
    if (hybrid && swap)
    {
        for (int pane : {1, 2})
        {
            const float* m = screens.matrices[pane];
            const Point start = LogicalPoint(m, {129, 97});
            CheckTouch(layout, m, int(start.x), int(start.y), false);
            const Point across = LogicalPoint(screens.matrices[3 - pane], {129, 97});
            CheckTouch(layout, m, int(across.x), int(across.y), true);
        }
    }
}
} // namespace

int main()
{
    CheckNativeAnchors();
    int cases = 0;
    for (int type = screenLayout_Natural; type < screenLayout_MAX; ++type)
        for (int rotation = screenRot_0Deg; rotation < screenRot_MAX; ++rotation)
            for (ScreenSizing sizing : {screenSizing_Even, screenSizing_EmphTop, screenSizing_EmphBot,
                                       screenSizing_TopOnly, screenSizing_BotOnly})
                for (bool swap : {false, true})
                    for (bool integer : {false, true})
                    {
                        CheckLayout(1181, 1003, ScreenLayoutType(type), ScreenRotation(rotation), sizing, swap, integer);
                        ++cases;
                    }
    std::printf("ScreenLayout touch: native anchor and clamp checks, %d layouts at five device-pixel ratios passed.\n", cases);
}
