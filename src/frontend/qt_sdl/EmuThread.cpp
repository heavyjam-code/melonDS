/*
    Copyright 2016-2026 melonDS team

    This file is part of melonDS.

    melonDS is free software: you can redistribute it and/or modify it under
    the terms of the GNU General Public License as published by the Free
    Software Foundation, either version 3 of the License, or (at your option)
    any later version.

    melonDS is distributed in the hope that it will be useful, but WITHOUT ANY
    WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS
    FOR A PARTICULAR PURPOSE. See the GNU General Public License for more details.

    You should have received a copy of the GNU General Public License along
    with melonDS. If not, see http://www.gnu.org/licenses/.
*/

#include <stdlib.h>
#include <time.h>
#include <stdio.h>
#include <string.h>

#include <optional>
#include <vector>
#include <string>
#include <algorithm>
#include <cmath>

#include <SDL2/SDL.h>

#include "main.h"

#include "types.h"
#include "version.h"

#include "ScreenLayout.h"

#include "Args.h"
#include "NDS.h"
#include "NDSCart.h"
#include "GBACart.h"
#include "GPU.h"
#include "LatencyTrace.h"
#include "SPU.h"
#include "Wifi.h"
#include "Platform.h"
#include "LocalMP.h"
#include "Config.h"
#include "RTC.h"
#include "DSi.h"
#include "DSi_I2C.h"
#include "GPU_Soft.h"
#include "GPU_OpenGL.h"

#include "Savestate.h"

#include "EmuInstance.h"

#if defined(VULKAN_ENABLED) && defined(_WIN32)
#include <qt_windows.h>
#endif

#ifdef VULKAN_ENABLED
#include <chrono>
#include "FramePacer.h"
#include "Vulkan2D.h"
#include "Vulkan3D.h"
#endif

using namespace melonDS;


EmuThread::EmuThread(EmuInstance* inst, QObject* parent) : QThread(parent)
{
    emuInstance = inst;

    emuStatus = emuStatus_Paused;
    emuPauseStack = emuPauseStackRunning;
    emuActive = false;
}

void EmuThread::attachWindow(MainWindow* window)
{
    connect(this, SIGNAL(windowTitleChange(QString)), window, SLOT(onTitleUpdate(QString)));
    connect(this, SIGNAL(windowEmuStart()), window, SLOT(onEmuStart()));
    connect(this, SIGNAL(windowEmuStop()), window, SLOT(onEmuStop()));
    connect(this, SIGNAL(windowEmuPause(bool)), window, SLOT(onEmuPause(bool)));
    connect(this, SIGNAL(windowEmuReset()), window, SLOT(onEmuReset()));
    connect(this, SIGNAL(windowFullscreenToggle()), window, SLOT(onFullscreenToggled()));
    connect(this, SIGNAL(screenEmphasisToggle()), window, SLOT(onScreenEmphasisToggled()));

    if (window->winHasMenu())
    {
        connect(this, SIGNAL(windowLimitFPSChange()), window->actLimitFramerate, SLOT(trigger()));
        connect(this, SIGNAL(swapScreensToggle()), window->actScreenSwap, SLOT(trigger()));
    }
}

void EmuThread::attachPanel(ScreenPanel* panel)
{
    connect(this, SIGNAL(autoScreenSizingChange(int)), panel, SLOT(onAutoScreenSizingChanged(int)));
    QMetaObject::invokeMethod(panel, "onAutoScreenSizingChanged", Q_ARG(int, autoScreenSizing.load()));
}

void EmuThread::detachWindow(MainWindow* window)
{
    disconnect(this, SIGNAL(windowTitleChange(QString)), window, SLOT(onTitleUpdate(QString)));
    disconnect(this, SIGNAL(windowEmuStart()), window, SLOT(onEmuStart()));
    disconnect(this, SIGNAL(windowEmuStop()), window, SLOT(onEmuStop()));
    disconnect(this, SIGNAL(windowEmuPause(bool)), window, SLOT(onEmuPause(bool)));
    disconnect(this, SIGNAL(windowEmuReset()), window, SLOT(onEmuReset()));
    disconnect(this, SIGNAL(autoScreenSizingChange(int)), window->panel, SLOT(onAutoScreenSizingChanged(int)));
    disconnect(this, SIGNAL(windowFullscreenToggle()), window, SLOT(onFullscreenToggled()));
    disconnect(this, SIGNAL(screenEmphasisToggle()), window, SLOT(onScreenEmphasisToggled()));

    if (window->winHasMenu())
    {
        disconnect(this, SIGNAL(windowLimitFPSChange()), window->actLimitFramerate, SLOT(trigger()));
        disconnect(this, SIGNAL(swapScreensToggle()), window->actScreenSwap, SLOT(trigger()));
    }
}

void EmuThread::updateVideoSettings()
{
    // Read the mutable config on the GUI thread. The emulation thread
    // adopts an entire configuration at one guest frame boundary.
    auto& cfg = emuInstance->getGlobalConfig();
    VideoConfig next;
    next.renderer = cfg.GetInt("3D.Renderer");
    next.settings = {
        .ScaleFactor = cfg.GetInt("3D.GL.ScaleFactor"),
        .Threaded = cfg.GetBool("3D.Soft.Threaded"),
        .HiresCoordinates = cfg.GetBool("3D.GL.HiresCoordinates"),
        .BetterPolygons = cfg.GetBool("3D.GL.BetterPolygons")
    };
#ifdef VULKAN_ENABLED
    next.vulkan = next.renderer == renderer3D_Software && emuInstance->mainWindow && emuInstance->mainWindow->hasVulkan();
    if (next.vulkan)
    {
        next.early = cfg.GetBool("Screen.VulkanEarlyPresent");
        next.pacing = cfg.GetBool("Screen.VulkanFramePacing");
        next.skipDuplicates = cfg.GetBool("Screen.VulkanSkipDuplicateFrames");
        if (cfg.GetBool("Screen.Vulkan2D"))
            next.vulkanLevel = cfg.GetBool("Screen.Vulkan3D") ? 2 : 1;
        if (next.vulkanLevel == 2)
            next.vulkanScale = cfg.GetInt("3D.Vulkan.ScaleFactor");
    }
#endif
    QMutexLocker lock(&videoConfigMutex);
    pendingVideo = next;
    videoSettingsDirty = true;
}

void EmuThread::run()
{
    LatencyTrace::BindInstance(emuInstance->instanceID);

    {
        QMutexLocker lock(&videoConfigMutex);
        video = pendingVideo;
    }
    u32 mainScreenPos[3];

    //emuInstance->updateConsole();
    // No carts are inserted when melonDS first boots

    mainScreenPos[0] = 0;
    mainScreenPos[1] = 0;
    mainScreenPos[2] = 0;
    autoScreenSizing = 0;

    if (emuInstance->usesOpenGL())
    {
        emuInstance->initOpenGL(0);

        useOpenGL = true;
        videoRenderer = video.renderer;
    }
    else
    {
        useOpenGL = false;
        videoRenderer = 0;
    }

    //updateRenderer();
    videoSettingsDirty = true;

    u32 nframes = 0;
    perfCountsSec = 1.0 / SDL_GetPerformanceFrequency();
    double lastTime = SDL_GetPerformanceCounter() * perfCountsSec;
    double frameLimitError = 0.0;
    double lastMeasureTime = lastTime;
#ifdef VULKAN_ENABLED
    FramePacer pacer;
#endif

    u32 winUpdateCount = 0, winUpdateFreq = 1;
    u8 dsiVolumeLevel = 0x1F;

    char melontitle[100];

    bool fastforward = false;
    bool slowmo = false;
    emuInstance->fastForwardToggled = false;
    emuInstance->slowmoToggled = false;

    while (emuStatus != emuStatus_Exit)
    {
        if (emuInstance->instanceID == 0)
            MPInterface::Get().Process();

        const bool advancing = emuStatus == emuStatus_Running || emuStatus == emuStatus_FrameStep;
#ifdef VULKAN_ENABLED
        const bool paceFrame = emuStatus == emuStatus_Running && vulkanPacing();
        const auto pacingStart = paceFrame ? FramePacer::Clock::now() : FramePacer::Clock::time_point {};
#endif
        if (LatencyTrace::Enabled() && advancing)
            LatencyTrace::BeginFrame();

#ifdef VULKAN_ENABLED
        if (advancing)
            prepareVideoFrame();
#endif
        const auto input = emuInstance->inputProcess();

        if (emuInstance->hotkeyPressed(HK_FrameLimitToggle)) emit windowLimitFPSChange();

        if (emuInstance->hotkeyPressed(HK_Pause)) emuTogglePause();
        if (emuInstance->hotkeyPressed(HK_Reset)) emuReset();
        if (emuInstance->hotkeyPressed(HK_FrameStep)) emuFrameStep();

        if (emuInstance->hotkeyPressed(HK_FullscreenToggle)) emit windowFullscreenToggle();

        if (emuInstance->hotkeyPressed(HK_SwapScreens)) emit swapScreensToggle();
        if (emuInstance->hotkeyPressed(HK_SwapScreenEmphasis)) emit screenEmphasisToggle();

        if (emuStatus == emuStatus_Running || emuStatus == emuStatus_FrameStep)
        {
            if (emuStatus == emuStatus_FrameStep) emuStatus = emuStatus_Paused;

            if (emuInstance->hotkeyPressed(HK_SolarSensorDecrease))
            {
                int level = emuInstance->nds->GBACartSlot.SetInput(GBACart::Input_SolarSensorDown, true);
                if (level != -1)
                {
                    emuInstance->osdAddMessage(0, "Solar sensor level: %d", level);
                }
            }
            if (emuInstance->hotkeyPressed(HK_SolarSensorIncrease))
            {
                int level = emuInstance->nds->GBACartSlot.SetInput(GBACart::Input_SolarSensorUp, true);
                if (level != -1)
                {
                    emuInstance->osdAddMessage(0, "Solar sensor level: %d", level);
                }
            }

            if (emuInstance->nds->ConsoleType == 1)
            {
                DSi* dsi = static_cast<DSi*>(emuInstance->nds);
                double currentTime = SDL_GetPerformanceCounter() * perfCountsSec;

                // Handle power button
                if (emuInstance->hotkeyDown(HK_PowerButton))
                {
                    dsi->I2C.GetBPTWL()->SetPowerButtonHeld(currentTime);
                }
                else if (emuInstance->hotkeyReleased(HK_PowerButton))
                {
                    dsi->I2C.GetBPTWL()->SetPowerButtonReleased(currentTime);
                }

                // Handle volume buttons
                if (emuInstance->hotkeyDown(HK_VolumeUp))
                {
                    dsi->I2C.GetBPTWL()->SetVolumeSwitchHeld(DSi_BPTWL::volumeKey_Up);
                }
                else if (emuInstance->hotkeyReleased(HK_VolumeUp))
                {
                    dsi->I2C.GetBPTWL()->SetVolumeSwitchReleased(DSi_BPTWL::volumeKey_Up);
                }

                if (emuInstance->hotkeyDown(HK_VolumeDown))
                {
                    dsi->I2C.GetBPTWL()->SetVolumeSwitchHeld(DSi_BPTWL::volumeKey_Down);
                }
                else if (emuInstance->hotkeyReleased(HK_VolumeDown))
                {
                    dsi->I2C.GetBPTWL()->SetVolumeSwitchReleased(DSi_BPTWL::volumeKey_Down);
                }

                dsi->I2C.GetBPTWL()->ProcessVolumeSwitchInput(currentTime);
            }

            if (useOpenGL)
                emuInstance->makeCurrentGL();

            // update render settings if needed
            if (videoSettingsDirty.exchange(false))
            {
                {
                    QMutexLocker lock(&videoConfigMutex);
                    video = pendingVideo;
                }
#ifdef VULKAN_ENABLED
                if (!video.early)
                {
                    slowEarlyPresents = 0;
                    earlyDisabled = false;
                }
#endif
                emuInstance->renderLock.lock();
                if (useOpenGL)
                {
                    emuInstance->setVSyncGL(true);
                    videoRenderer = video.renderer;
                }
#ifdef OGLRENDERER_ENABLED
                else
#endif
                {
                    videoRenderer = 0;
                }

                updateRenderer();

                emuInstance->renderLock.unlock();
            }

            // process input and hotkeys
            LatencyTrace::Mark("input.apply", input.Keys);
            emuInstance->nds->SetKeyMask(input.Keys);

            if (input.Touching)
                emuInstance->nds->TouchScreen(input.TouchX, input.TouchY);
            else
                emuInstance->nds->ReleaseScreen();

            if (emuInstance->hotkeyPressed(HK_Lid))
            {
                bool lid = !emuInstance->nds->IsLidClosed();
                emuInstance->nds->SetLidClosed(lid);
                emuInstance->osdAddMessage(0, lid ? "Lid closed" : "Lid opened");
            }

            // auto screen layout
            {
                mainScreenPos[2] = mainScreenPos[1];
                mainScreenPos[1] = mainScreenPos[0];
                mainScreenPos[0] = emuInstance->nds->PowerControl9 >> 15;

                int guess;
                if (mainScreenPos[0] == mainScreenPos[2] &&
                    mainScreenPos[0] != mainScreenPos[1])
                {
                    // constant flickering, likely displaying 3D on both screens
                    // TODO: when both screens are used for 2D only...???
                    guess = screenSizing_Even;
                }
                else
                {
                    if (mainScreenPos[0] == 1)
                        guess = screenSizing_EmphTop;
                    else
                        guess = screenSizing_EmphBot;
                }

                if (guess != autoScreenSizing)
                {
                    autoScreenSizing = guess;
                    emit autoScreenSizingChange(autoScreenSizing);
                }
            }

            // RTC sync
            emuInstance->syncRTC();


            // emulate
            u32 nlines;
            const bool compilingShaders = emuInstance->nds->GPU.GetRenderer().NeedsShaderCompile();
            if (compilingShaders)
            {
                LatencyTrace::Mark("video.shader_compile.begin");
                compileShaders();
                LatencyTrace::Mark("video.shader_compile.end");
                nlines = 1;
            }
            else
            {
                LatencyTrace::Mark("guest.frame.begin");
#ifdef VULKAN_ENABLED
                nlines = runGuestFrame();
#else
                nlines = emuInstance->nds->RunFrame();
#endif
                LatencyTrace::Mark("guest.frame.end", nlines);
            }

            if (emuInstance->ndsSave)
                emuInstance->ndsSave->CheckFlush();

            if (emuInstance->gbaSave)
                emuInstance->gbaSave->CheckFlush();

            if (emuInstance->firmwareSave)
                emuInstance->firmwareSave->CheckFlush();

#ifdef VULKAN_ENABLED
            if (compilingShaders || !earlyDone)
                emuInstance->drawScreen(!compilingShaders && skipDuplicates());
#else
            emuInstance->drawScreen();
#endif

#ifdef MELONCAP
            MelonCap::Update();
#endif // MELONCAP

            winUpdateCount++;
            if (winUpdateCount >= winUpdateFreq && !useOpenGL)
            {
                emit windowUpdate();
                winUpdateCount = 0;
            }
            
            if (emuInstance->hotkeyPressed(HK_FastForwardToggle)) emuInstance->fastForwardToggled = !emuInstance->fastForwardToggled;
            if (emuInstance->hotkeyPressed(HK_SlowMoToggle)) emuInstance->slowmoToggled = !emuInstance->slowmoToggled;

            if (emuInstance->hotkeyPressed(HK_AudioMuteToggle)) emuInstance->toggleAudioMute();

            bool enablefastforward = emuInstance->hotkeyDown(HK_FastForward) | emuInstance->fastForwardToggled;
            bool enableslowmo = emuInstance->hotkeyDown(HK_SlowMo) | emuInstance->slowmoToggled;

            if (useOpenGL)
            {
                // when using OpenGL: when toggling fast-forward or slowmo, change the vsync interval
                if ((enablefastforward || enableslowmo) && !(fastforward || slowmo))
                {
                    emuInstance->setVSyncGL(false);
                }
                else if (!(enablefastforward || enableslowmo) && (fastforward || slowmo))
                {
                    emuInstance->setVSyncGL(true);
                }
            }

            fastforward = enablefastforward;
            slowmo = enableslowmo;
            emuInstance->updateFastForwardMute(fastforward);

            const bool limitFPS = emuInstance->doLimitFPS.load(std::memory_order_relaxed);
            const bool syncAudio = emuInstance->doAudioSync.load(std::memory_order_relaxed);
            double selectedFPS = emuInstance->targetFPS;
            if (slowmo) selectedFPS = emuInstance->slowmoFPS;
            else if (fastforward) selectedFPS = emuInstance->fastForwardFPS;
            else if (!limitFPS && !syncAudio) selectedFPS = 1000.0;
            emuInstance->curFPS.store(selectedFPS, std::memory_order_relaxed);

            if (emuInstance->audioDSiVolumeSync && emuInstance->nds->ConsoleType == 1)
            {
                DSi* dsi = static_cast<DSi*>(emuInstance->nds);
                u8 volumeLevel = dsi->I2C.GetBPTWL()->GetVolumeLevel();
                if (volumeLevel != dsiVolumeLevel)
                {
                    dsiVolumeLevel = volumeLevel;
                    emit syncVolumeLevel();
                }

                emuInstance->audioVolume = volumeLevel * (256.0 / 31.0);
            }

            if (syncAudio && !(fastforward || slowmo))
            {
                LatencyTrace::Mark("audio.sync.begin");
                emuInstance->audioSync();
                LatencyTrace::Mark("audio.sync.end");
            }

            double frametimeStep = nlines / (selectedFPS * 263.0);

            if (frametimeStep < 0.001) frametimeStep = 0.001;

#ifdef VULKAN_ENABLED
            const bool useDeadline = paceFrame && limitFPS && vulkanPacing() &&
                                     !compilingShaders && std::isfinite(frametimeStep);
            if (useDeadline)
            {
                using Clock = FramePacer::Clock;
                using Nanoseconds = std::chrono::nanoseconds;
                const auto now = Clock::now();
                const auto period = std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(frametimeStep));
                const auto [deadline, rebaseLateness] = pacer.Advance(pacingStart, now, period, selectedFPS);
                if (rebaseLateness != Clock::duration::zero())
                    LatencyTrace::Mark("pacer.deadline.rebase", std::chrono::duration_cast<Nanoseconds>(rebaseLateness).count());
                if (deadline > now)
                {
                    LatencyTrace::Mark("pacer.deadline.wait.begin", std::chrono::duration_cast<Nanoseconds>(deadline - now).count());
                    pacer.WaitUntil(deadline);
                    if (LatencyTrace::Enabled())
                        LatencyTrace::Mark("pacer.deadline.wait.end", std::chrono::duration_cast<Nanoseconds>(Clock::now() - deadline).count());
                }
                frameLimitError = 0.0;
                lastTime = SDL_GetPerformanceCounter() * perfCountsSec;
            }
            else
                pacer.Reset();

            if (!useDeadline && limitFPS)
#else
            if (limitFPS)
#endif
            {
                double curtime = SDL_GetPerformanceCounter() * perfCountsSec;

                frameLimitError += frametimeStep - (curtime - lastTime);
                if (frameLimitError < -frametimeStep)
                    frameLimitError = -frametimeStep;
                if (frameLimitError > frametimeStep)
                    frameLimitError = frametimeStep;

                if (const auto delayMs = round(frameLimitError * 1000.0); delayMs > 0.0)
                {
                    LatencyTrace::Mark("limiter.sleep.begin", static_cast<std::int64_t>(delayMs));
                    SDL_Delay(delayMs);
                    double timeBeforeSleep = curtime;
                    curtime = SDL_GetPerformanceCounter() * perfCountsSec;
                    frameLimitError -= curtime - timeBeforeSleep;
                    if (LatencyTrace::Enabled())
                    {
                        const auto overshootNs = static_cast<std::int64_t>((curtime - timeBeforeSleep) * 1e9 - delayMs * 1e6);
                        LatencyTrace::Mark("limiter.sleep.end", overshootNs);
                    }
                }

                lastTime = curtime;
            }

            nframes++;
            if (nframes >= 30)
            {
                double time = SDL_GetPerformanceCounter() * perfCountsSec;
                double dt = time - lastMeasureTime;
                lastMeasureTime = time;

                u32 fps = round(nframes / dt);
                nframes = 0;

                float fpstarget = 1.0/frametimeStep;

                winUpdateFreq = fps / (u32)round(fpstarget);
                if (winUpdateFreq < 1)
                    winUpdateFreq = 1;
                    
                double actualfps = (59.8261 * 263.0) / nlines;
                snprintf(melontitle, sizeof(melontitle), "[%d/%.0f] melonDS " MELONDS_VERSION, fps, actualfps);
                changeWindowTitle(melontitle);
            }

            LatencyTrace::EndFrame();
        }
        else
        {
            // paused
#ifdef VULKAN_ENABLED
            pacer.Reset();
#endif
            nframes = 0;
            lastTime = SDL_GetPerformanceCounter() * perfCountsSec;
            lastMeasureTime = lastTime;

            emit windowUpdate();

            snprintf(melontitle, sizeof(melontitle), "melonDS " MELONDS_VERSION);
            changeWindowTitle(melontitle);

            SDL_Delay(75);

            emuInstance->drawScreen();
        }

        handleMessages();
    }
}

#ifdef VULKAN_ENABLED
void EmuThread::prepareVideoFrame()
{
    earlyReady = false;
    if (!video.vulkan || !emuActive || emuInstance->nds->GPU.GetRenderer().NeedsShaderCompile())
        return;

    // Reclaim the one display slot before polling. A busy slot only defers
    // the early attempt. The normal frame boundary will check again.
    LatencyTrace::Mark("vk.admission.begin");
    earlyReady = emuInstance->prepareVideoFrame();
    LatencyTrace::Mark("vk.admission.end", earlyReady);
}

u32 EmuThread::runGuestFrame()
{
    auto& nds = *emuInstance->nds;
    QMutexLocker deviceLock(requestedVulkanLevel ? &emuInstance->vulkanRenderMutex : nullptr);
    SetVulkanChangeTracking(nds.GetRenderer(), video.skipDuplicates);
    earlyDone = false;
    u32 lines;
    if (video.early && earlyReady && !earlyDisabled)
    {
        // The drawing pair is available only during the callback. The core
        // may leave RunFrame without VBlank, e.g. when the guest sleeps.
        struct ClearCallback
        {
            GPU& gpu;
            ~ClearCallback() { gpu.SetFrameReadyCallback(nullptr, nullptr); }
        } clear {nds.GPU};
        nds.GPU.SetFrameReadyCallback([](void* data, u64 frameID)
        {
            static_cast<EmuThread*>(data)->onFrameReady(frameID);
        }, this);
        lines = nds.RunFrame();
    }
    else
        lines = nds.RunFrame();

    if (activeVulkanLevel && VulkanRendererLevel(nds.GetRenderer()) != activeVulkanLevel)
        reportVulkanRenderer(false);
    return lines;
}

void EmuThread::onFrameReady(u64 frameID)
{
    using namespace std::chrono;
    LatencyTrace::Mark("vk.early.begin", frameID);
    const auto start = steady_clock::now();
    const auto result = emuInstance->presentEarly(skipDuplicates());
    const auto elapsed = steady_clock::now() - start;
    earlyDone = result != EmuInstance::EarlyPresent::Retry;
    if (result == EmuInstance::EarlyPresent::Duplicate)
    {
        // This says nothing about how long presenting takes, so don't let it end a series of stalls.
        LatencyTrace::Mark("vk.early.duplicate", frameID);
        return;
    }
    LatencyTrace::Mark(earlyDone ? "vk.early.presented" : "vk.early.retry", frameID);

    // Repeated WSI stalls inside guest execution can disrupt audio and
    // scanline timing. Allow isolated resize stalls and retry on re-enable.
    slowEarlyPresents = elapsed > milliseconds(2) ? slowEarlyPresents + 1 : 0;
    if (slowEarlyPresents >= 3)
    {
        earlyDisabled = true;
        LatencyTrace::Mark("vk.early.disabled", duration_cast<nanoseconds>(elapsed).count());
        Platform::Log(Platform::LogLevel::Warn, "Vulkan: early presentation disabled after repeated stalls\n");
        emuInstance->osdAddMessage(0xFFA0A0, "Early presentation stalled, using end of frame");
    }
}

void EmuThread::reportVulkanRenderer(bool afterRebuild)
{
    const auto& renderer = emuInstance->nds->GetRenderer();
    activeVulkanLevel = VulkanRendererLevel(renderer);
    if (activeVulkanLevel != requestedVulkanLevel)
    {
        LatencyTrace::Mark("video.renderer.vulkan_fallback", activeVulkanLevel);
        Platform::Log(Platform::LogLevel::Warn, "Vulkan renderer fallback: requested level %d, active level %d\n",
                      requestedVulkanLevel, activeVulkanLevel);
    }
    switch (activeVulkanLevel)
    {
    case 2: LatencyTrace::Mark("video.renderer.vulkan_3d"); break;
    case 1: LatencyTrace::Mark("video.renderer.vulkan_2d"); break;
    default: LatencyTrace::Mark("video.renderer.software"); break;
    }

    if (!afterRebuild || activeVulkanLevel != 2)
        return;

    Vulkan3DStats stats;
    const u32 requestedScale = Vulkan3DRequestedScale(requestedVulkanScale);
    if (GetVulkan3DStats(renderer, stats) && stats.scale < requestedScale)
    {
        LatencyTrace::Mark("video.renderer.vulkan_scale_fallback", stats.scale);
        Platform::Log(Platform::LogLevel::Warn, "Vulkan 3D: requested %ux, using %ux resolution\n",
                      requestedScale, stats.scale);
        emuInstance->osdAddMessage(0xFFA0A0, "Vulkan 3D: requested %ux, using %ux resolution",
                                  requestedScale, stats.scale);
    }
}
#endif

void EmuThread::sendMessage(Message msg, std::optional<MessageType> first)
{
    // An emulation-thread hotkey must never satisfy an unrelated GUI wait.
    // Only the last message in an atomic batch needs an acknowledgement.
    if (QThread::currentThread() != this)
        msg.complete = std::make_shared<QSemaphore>();
    {
        QMutexLocker lock(&msgMutex);
        // Startup and teardown can deliver focus changes before the loop
        // starts or after its final message. There is no receiver then.
        if (!isRunning() || exitRequested) return;
        if (msg.type == msg_Exit) exitRequested = true;
        if (first) msgQueue.enqueue({.type = *first});
        msgQueue.enqueue(msg);
    }
    if (!msg.complete) return;

#if defined(VULKAN_ENABLED) && defined(_WIN32)
    // Boot, save and pause still require a synchronous result. A Win32
    // swapchain call can synchronously message the HWND owner while it waits.
    // Service sent messages only, without re-entering queued Qt UI actions.
    if (QThread::currentThread() == thread())
    {
        while (!msg.complete->tryAcquire(1, 1))
        {
            MSG message;
            PeekMessageW(&message, nullptr, 0, 0, PM_NOREMOVE | PM_QS_SENDMESSAGE);
        }
        return;
    }
#endif
    msg.complete->acquire();
}

void EmuThread::handleMessages()
{
    QMutexLocker lock(&msgMutex);
    while (!msgQueue.empty())
    {
        Message msg = msgQueue.dequeue();
        lock.unlock();
#ifdef VULKAN_ENABLED
        // Boot, reset, shutdown and savestates may also touch a GPU renderer.
        // Never hold this lock across an acknowledgement or a borrowed GL context.
        QMutexLocker deviceLock(requestedVulkanLevel && msg.type != msg_DeInitGL
                                ? &emuInstance->vulkanRenderMutex : nullptr);
#endif
        switch (msg.type)
        {
        case msg_Exit:
            emuStatus = emuStatus_Exit;
            emuPauseStack = emuPauseStackRunning;

            emuInstance->audioDisable();
            MPInterface::Get().End(emuInstance->instanceID);
            break;

        case msg_EmuRun:
            emuStatus = emuStatus_Running;
            emuPauseStack = emuPauseStackRunning;
            emuActive = true;

            emuInstance->audioEnable();
            emit windowEmuStart();
            break;

        case msg_EmuPause:
            emuPauseStack++;
            if (emuPauseStack > emuPauseStackPauseThreshold) break;

            prevEmuStatus = emuStatus;
            emuStatus = emuStatus_Paused;

            if (prevEmuStatus != emuStatus_Paused)
            {
                emuInstance->audioDisable();
                emit windowEmuPause(true);
                emuInstance->osdAddMessage(0, "Paused");
            }
            break;

        case msg_EmuUnpause:
            if (emuPauseStack < emuPauseStackPauseThreshold) break;

            emuPauseStack--;
            if (emuPauseStack >= emuPauseStackPauseThreshold) break;

            emuStatus = prevEmuStatus;

            if (emuStatus != emuStatus_Paused)
            {
                emuInstance->audioEnable();
                emit windowEmuPause(false);
                emuInstance->osdAddMessage(0, "Resumed");
            }
            break;

        case msg_EmuStop:
            if (msg.param.value<bool>())
                emuInstance->nds->Stop();
            emuStatus = emuStatus_Paused;
            emuActive = false;

            emuInstance->audioDisable();
            emit windowEmuStop();
            break;

        case msg_EmuFrameStep:
            emuStatus = emuStatus_FrameStep;
            break;

        case msg_EmuReset:
            emuInstance->reset();

            emuStatus = emuStatus_Running;
            emuPauseStack = emuPauseStackRunning;
            emuActive = true;

            emuInstance->audioEnable();
            emit windowEmuReset();
            emuInstance->osdAddMessage(0, "Reset");
            break;

        case msg_InitGL:
            emuInstance->initOpenGL(msg.param.value<int>());
            useOpenGL = true;
            break;

        case msg_DeInitGL:
            // Drain captures and destroy any accelerated renderer while its
            // primary context is still valid, including when switching paused.
            if (msg.param.value<int>() == 0 && emuInstance->nds && lastVideoRenderer > renderer3D_Software)
            {
                emuInstance->makeCurrentGL();
                videoRenderer = renderer3D_Software;
                updateRenderer();
            }
            emuInstance->deinitOpenGL(msg.param.value<int>());
            if (msg.param.value<int>() == 0)
                useOpenGL = false;
            break;

        case msg_BorrowGL:
            emuInstance->releaseGL();
            break;

        case msg_BootROM:
            msgResult = 0;
            if (!emuInstance->loadROM(msg.param.value<QStringList>(), true, msgError))
                break;

            assert(emuInstance->nds != nullptr);
            emuInstance->nds->Start();
            msgResult = 1;
            break;

        case msg_BootFirmware:
            msgResult = 0;
            if (!emuInstance->bootToMenu(msgError))
                break;

            assert(emuInstance->nds != nullptr);
            emuInstance->nds->Start();
            msgResult = 1;
            break;

        case msg_InsertCart:
            msgResult = 0;
            if (!emuInstance->loadROM(msg.param.value<QStringList>(), false, msgError))
                break;

            msgResult = 1;
            break;

        case msg_EjectCart:
            emuInstance->ejectCart();
            break;

        case msg_InsertGBACart:
            msgResult = 0;
            if (!emuInstance->loadGBAROM(msg.param.value<QStringList>(), msgError))
                break;

            msgResult = 1;
            break;

        case msg_InsertGBAAddon:
            msgResult = 0;
            emuInstance->loadGBAAddon(msg.param.value<int>(), msgError);
            msgResult = 1;
            break;

        case msg_EjectGBACart:
            emuInstance->ejectGBACart();
            break;

        case msg_SaveState:
            msgResult = emuInstance->saveState(msg.param.value<QString>().toStdString());
            break;

        case msg_LoadState:
            msgResult = emuInstance->loadState(msg.param.value<QString>().toStdString());
            break;

        case msg_UndoStateLoad:
            emuInstance->undoStateLoad();
            msgResult = 1;
            break;

        case msg_ImportSavefile:
            {
                msgResult = 0;
                auto f = Platform::OpenFile(msg.param.value<QString>().toStdString(), Platform::FileMode::Read);
                if (!f) break;

                u32 len = FileLength(f);

                std::unique_ptr<u8[]> data = std::make_unique<u8[]>(len);
                Platform::FileRewind(f);
                Platform::FileRead(data.get(), len, 1, f);

                assert(emuInstance->nds != nullptr);
                emuInstance->nds->SetNDSSave(data.get(), len);

                CloseFile(f);
                msgResult = 1;
            }
            break;

        case msg_EnableCheats:
            emuInstance->enableCheats(msg.param.value<bool>());
            break;
        }

#ifdef VULKAN_ENABLED
        if (deviceLock.mutex()) deviceLock.unlock();
#endif
        if (msg.complete) msg.complete->release();
        if (msg.type == msg_BorrowGL) glReturned.acquire();
        lock.relock();
    }
}

void EmuThread::changeWindowTitle(char* title)
{
    emit windowTitleChange(QString(title));
}

void EmuThread::initContext(int win)
{
    sendMessage({.type = msg_InitGL, .param = win});
}

void EmuThread::deinitContext(int win)
{
    sendMessage({.type = msg_DeInitGL, .param = win});
}

void EmuThread::borrowGL()
{
    sendMessage(msg_BorrowGL);
}

void EmuThread::returnGL()
{
    glReturned.release();
}

void EmuThread::emuRun()
{
    sendMessage(msg_EmuRun);
}

void EmuThread::emuPause(bool broadcast)
{
    sendMessage(msg_EmuPause);

    if (broadcast)
        emuInstance->broadcastCommand(InstCmd_Pause);
}

void EmuThread::emuUnpause(bool broadcast)
{
    sendMessage(msg_EmuUnpause);

    if (broadcast)
        emuInstance->broadcastCommand(InstCmd_Unpause);
}

void EmuThread::emuTogglePause(bool broadcast)
{
    if (emuStatus == emuStatus_Paused)
        emuUnpause(broadcast);
    else
        emuPause(broadcast);
}

void EmuThread::emuStop(bool external)
{
    sendMessage({.type = msg_EmuStop, .param = external});
}

void EmuThread::emuExit()
{
    sendMessage(msg_Exit);
}

void EmuThread::emuFrameStep()
{
    std::optional<MessageType> first;
    if (emuPauseStack < emuPauseStackPauseThreshold) first = msg_EmuPause;
    sendMessage({.type = msg_EmuFrameStep}, first);
}

void EmuThread::emuReset()
{
    sendMessage(msg_EmuReset);
}

bool EmuThread::emuIsRunning()
{
    return emuStatus == emuStatus_Running;
}

bool EmuThread::emuIsActive()
{
    return emuActive;
}

int EmuThread::bootROM(const QStringList& filename, QString& errorstr)
{
    sendMessage({.type = msg_BootROM, .param = filename});
    if (!msgResult)
    {
        errorstr = msgError;
        return msgResult;
    }

    sendMessage(msg_EmuRun);
    errorstr = "";
    return msgResult;
}

int EmuThread::bootFirmware(QString& errorstr)
{
    sendMessage(msg_BootFirmware);
    if (!msgResult)
    {
        errorstr = msgError;
        return msgResult;
    }

    sendMessage(msg_EmuRun);
    errorstr = "";
    return msgResult;
}

int EmuThread::insertCart(const QStringList& filename, bool gba, QString& errorstr)
{
    MessageType msgtype = gba ? msg_InsertGBACart : msg_InsertCart;

    sendMessage({.type = msgtype, .param = filename});
    errorstr = msgResult ? "" : msgError;
    return msgResult;
}

void EmuThread::ejectCart(bool gba)
{
    sendMessage(gba ? msg_EjectGBACart : msg_EjectCart);
}

int EmuThread::insertGBAAddon(int type, QString& errorstr)
{
    sendMessage({.type = msg_InsertGBAAddon, .param = type});
    errorstr = msgResult ? "" : msgError;
    return msgResult;
}

int EmuThread::saveState(const QString& filename)
{
    sendMessage({.type = msg_SaveState, .param = filename});
    return msgResult;
}

int EmuThread::loadState(const QString& filename)
{
    sendMessage({.type = msg_LoadState, .param = filename});
    return msgResult;
}

int EmuThread::undoStateLoad()
{
    sendMessage(msg_UndoStateLoad);
    return msgResult;
}

int EmuThread::importSavefile(const QString& filename)
{
    sendMessage({.type = msg_ImportSavefile, .param = filename}, msg_EmuReset);
    return msgResult;
}

void EmuThread::enableCheats(bool enable)
{
    sendMessage({.type = msg_EnableCheats, .param = enable});
}

void EmuThread::updateRenderer()
{
    auto nds = emuInstance->nds;

    bool rebuild = videoRenderer != lastVideoRenderer;
#ifdef VULKAN_ENABLED
    const int level = useOpenGL ? 0 : video.vulkanLevel;
    const u32 scale = level == 2 ? video.vulkanScale : 1;
    QMutexLocker deviceLock(level || requestedVulkanLevel ? &emuInstance->vulkanRenderMutex : nullptr);
    rebuild |= requestedVulkanLevel != level || requestedVulkanScale != scale;
    requestedVulkanLevel = level;
    requestedVulkanScale = scale;
#endif
    if (rebuild)
    {
        switch (videoRenderer)
        {
            case renderer3D_Software:
            {
                std::unique_ptr<Renderer> renderer;
#ifdef VULKAN_ENABLED
                if (level)
                {
                    if (auto device = emuInstance->vulkanDevice.lock())
                        renderer = CreateVulkanRenderer(*nds, device, level == 2, scale);
                }
#endif
                if (!renderer)
                    renderer = std::make_unique<SoftRenderer>(*nds);
                nds->SetRenderer(std::move(renderer));
                break;
            }
#ifdef OGLRENDERER_ENABLED
            case renderer3D_OpenGL:
                nds->SetRenderer(std::make_unique<GLRenderer>(*nds, false));
                break;
            case renderer3D_OpenGLCompute:
                nds->SetRenderer(std::make_unique<GLRenderer>(*nds, true));
                break;
#endif
            default: __builtin_unreachable();
        }
    }
    lastVideoRenderer = videoRenderer;

    nds->GetRenderer().SetRenderSettings(video.settings);
#ifdef VULKAN_ENABLED
    if (level)
    {
        if (rebuild) reportVulkanRenderer(true);
        return;
    }
    activeVulkanLevel = 0;
#endif
    switch (videoRenderer)
    {
    case renderer3D_Software:      LatencyTrace::Mark("video.renderer.software"); break;
#ifdef OGLRENDERER_ENABLED
    case renderer3D_OpenGL:        LatencyTrace::Mark("video.renderer.opengl"); break;
    case renderer3D_OpenGLCompute: LatencyTrace::Mark("video.renderer.opengl_compute"); break;
#endif
    }
}

void EmuThread::compileShaders()
{
    auto& renderer = emuInstance->nds->GPU.GetRenderer();
    int currentShader, shadersCount;
    u64 startTime = SDL_GetPerformanceCounter();
    // kind of hacky to look at the wallclock, though it is easier than
    // than disabling vsync
    do
    {
        renderer.ShaderCompileStep(currentShader, shadersCount);
    }
    while (renderer.NeedsShaderCompile() &&
             (SDL_GetPerformanceCounter() - startTime) * perfCountsSec < 1.0 / 6.0);
    emuInstance->osdAddMessage(0, "Compiling shader %d/%d", currentShader+1, shadersCount);
}
