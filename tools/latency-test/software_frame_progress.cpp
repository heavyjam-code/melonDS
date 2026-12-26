#include <cassert>

#include "SoftwareFrame.h"

using melonDS::SoftwareFrame;
using melonDS::detail::SoftwareFrameProgress;
using melonDS::u32;
using melonDS::u64;

static void DrawLines(SoftwareFrameProgress& progress, u32 count = SoftwareFrame::Height)
{
    for (u32 line = 0; line < count; ++line)
        progress.DrawnScanline(line, line);
}

static void TestFrameProgress()
{
    constexpr u32 vblank = SoftwareFrame::Height;
    SoftwareFrameProgress progress;

    // Registration alone or a wakeup in the middle of the frame cannot seal.
    DrawLines(progress);
    assert(!progress.Seal(vblank, true));

    progress.Begin(true);
    DrawLines(progress);
    assert(progress.Seal(vblank, true));
    assert(!progress.Seal(vblank, true));

    // VBlank at a different physical row invalidates the handoff.
    progress.Begin(true);
    DrawLines(progress, vblank - 1);
    assert(!progress.Seal(vblank - 1, true));
    progress.DrawnScanline(vblank - 1, vblank - 1);
    assert(!progress.Seal(vblank, true));

    progress.Begin(true);
    for (u32 line = 1; line < vblank; ++line)
        progress.DrawnScanline(line, line);
    assert(!progress.Seal(vblank, true));

    progress.Begin(true);
    progress.DrawnScanline(0, 0);
    DrawLines(progress);
    assert(!progress.Seal(vblank, true));

    // Contiguous physical rows with an overridden guest VCOUNT are ineligible.
    progress.Begin(true);
    for (u32 line = 0; line < vblank; ++line)
        progress.DrawnScanline(line, line == 12 ? 13 : line);
    assert(!progress.Seal(vblank, true));

    // A sleep or abort condition can exist at startup or begin at VBlank.
    progress.Begin(false);
    DrawLines(progress);
    assert(!progress.Seal(vblank, true));

    progress.Begin(true);
    DrawLines(progress);
    assert(!progress.Seal(vblank, false));
    assert(!progress.Seal(vblank, true));

    progress.Begin(true);
    DrawLines(progress);
    progress.Cancel();
    assert(!progress.Seal(vblank, true));

    // Starting again after a skipped VBlank forgets the previous rows.
    progress.Begin(true);
    DrawLines(progress);
    progress.Begin(true);
    assert(!progress.Seal(vblank, true));

    progress.Begin(true);
    DrawLines(progress);
    assert(progress.Seal(vblank, true));
}

static void TestFrameVersions()
{
    SoftwareFrameProgress progress;
    assert(!progress.IsPublishing());
    assert(progress.PresentationId() == 0);
    assert(progress.GetCompletedId() == 0);

    progress.Begin(false);
    progress.Finish();
    const u64 previous = progress.GetCompletedId();
    assert(previous != 0);
    assert(progress.PresentationId() == previous);

    progress.Begin(true);
    DrawLines(progress);
    assert(progress.Seal(SoftwareFrame::Height, true));
    const u64 early = progress.BeginPublication();
    assert(early > previous);
    assert(progress.IsPublishing());
    assert(progress.PresentationId() == early);
    assert(progress.GetCompletedId() == previous);

    progress.EndPublication();
    // A RunFrame that returns asleep before the swap still has the prior front.
    progress.Cancel();
    assert(!progress.IsPublishing());
    assert(progress.PresentationId() == previous);
    progress.Finish();
    assert(progress.GetCompletedId() == early);
    assert(progress.PresentationId() == early);

    progress.Begin(true);
    DrawLines(progress);
    assert(progress.Seal(SoftwareFrame::Height, true));
    const u64 abandoned = progress.BeginPublication();
    progress.EndPublication();
    progress.Invalidate();
    assert(!progress.IsPublishing());
    assert(progress.PresentationId() == 0);
    assert(progress.GetCompletedId() == 0);

    progress.Begin(false);
    progress.Finish();
    assert(progress.GetCompletedId() > abandoned);
}

int main()
{
    TestFrameProgress();
    TestFrameVersions();
}
