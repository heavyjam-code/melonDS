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

#include "ScreenPanelVulkan.h"

#include <algorithm>
#include <cmath>
#include <optional>
#include <QDateTime>
#include <QGuiApplication>
#include <QPlatformSurfaceEvent>
#include <QPointer>
#include <QThread>
#include <QWindow>
#if !defined(_WIN32) && !defined(__APPLE__)
#include <qpa/qplatformnativeinterface.h>
#ifdef WAYLAND_ENABLED
#include <wayland-client.h>
#endif
#endif

#include "EmuInstance.h"
#include "LatencyTrace.h"
#include "Platform.h"
#include "SoftwareFrame.h"
#include "Vulkan2D.h"
#include "duckstation/window_info.h"

using namespace melonDS;

namespace
{

#if defined(WAYLAND_ENABLED) && !defined(_WIN32) && !defined(__APPLE__)
wl_display* getWaylandDisplay(QWindow* handle)
{
    void* display = nullptr;
#if QT_VERSION >= QT_VERSION_CHECK(6, 5, 0)
#ifdef QT_FEATURE_wayland
#if QT_CONFIG(wayland)
    if (const auto* wl = qGuiApp->nativeInterface<QNativeInterface::QWaylandApplication>())
        display = wl->display();
#endif
#else
    if (const auto* wl = qGuiApp->nativeInterface<QNativeInterface::QWaylandApplication>())
        display = wl->display();
#endif
#endif
    if (!display)
    {
        if (QPlatformNativeInterface* pni = QGuiApplication::platformNativeInterface())
        {
            if (handle)
                display = pni->nativeResourceForWindow("display", handle);
            if (!display)
                display = pni->nativeResourceForIntegration("wl_display");
        }
    }
    return static_cast<wl_display*>(display);
}
#endif

std::optional<WindowInfo> getVulkanWindowInfo(QWidget* widget, bool allowCreate)
{
    if (!widget || !qApp || QThread::currentThread() != qApp->thread())
    {
        Platform::Log(Platform::LogLevel::Error, "Vulkan: native window info must be queried on the GUI thread\n");
        return std::nullopt;
    }

    WindowInfo wi;

#if defined(_WIN32)
    const WId wid = allowCreate ? widget->winId() : widget->internalWinId();
    if (!wid)
        return std::nullopt;
    wi.type = WindowInfo::Type::Win32;
    wi.window_handle = reinterpret_cast<void*>(static_cast<uintptr_t>(wid));
#elif defined(__APPLE__)
    (void)allowCreate;
    return std::nullopt;
#else
    const QString platform_name = QGuiApplication::platformName();
    const bool isX11 = platform_name == QStringLiteral("xcb");
#if defined(WAYLAND_ENABLED)
    const bool isWayland = platform_name == QStringLiteral("wayland")
        || platform_name == QStringLiteral("wayland-egl");
#else
    const bool isWayland = false;
#endif
    if (!isX11 && !isWayland)
    {
        Platform::Log(Platform::LogLevel::Error, "Vulkan: unsupported Qt platform %s\n", platform_name.toStdString().c_str());
        return std::nullopt;
    }

    if (allowCreate && !widget->windowHandle())
        (void)widget->winId();

    QWindow* handle = widget->windowHandle();
    if (!handle)
        return std::nullopt;

    if (isX11)
    {
        wi.type = WindowInfo::Type::X11;
#if QT_VERSION >= QT_VERSION_CHECK(6, 2, 0)
#ifdef QT_FEATURE_xcb
#if QT_CONFIG(xcb)
        if (const auto* x11 = qGuiApp->nativeInterface<QNativeInterface::QX11Application>())
            wi.display_connection = x11->display();
#endif
#endif
#endif
        if (!wi.display_connection)
        {
            if (QPlatformNativeInterface* pni = QGuiApplication::platformNativeInterface())
                wi.display_connection = pni->nativeResourceForWindow("display", handle);
        }
        const WId wid = allowCreate ? widget->winId() : widget->internalWinId();
        if (!wi.display_connection || !wid)
            return std::nullopt;
        wi.window_handle = reinterpret_cast<void*>(static_cast<uintptr_t>(wid));
    }
#if defined(WAYLAND_ENABLED)
    else if (isWayland)
    {
        wi.type = WindowInfo::Type::Wayland;
        QPlatformNativeInterface* pni = QGuiApplication::platformNativeInterface();
        if (!pni)
            return std::nullopt;
        wi.display_connection = getWaylandDisplay(handle);
        wi.window_handle = pni->nativeResourceForWindow("surface", handle);
        if (!wi.display_connection || !wi.window_handle)
            return std::nullopt;
    }
#endif
#endif

    return wi;
}

void* getWaylandTopLevelSurface(const QWidget* widget)
{
#if defined(WAYLAND_ENABLED) && !defined(_WIN32) && !defined(__APPLE__)
    if (!widget || !qApp || QThread::currentThread() != qApp->thread())
        return nullptr;

    const QString platform_name = QGuiApplication::platformName();
    if (platform_name != QStringLiteral("wayland") && platform_name != QStringLiteral("wayland-egl"))
        return nullptr;

    QWindow* topLevel = widget->window() ? widget->window()->windowHandle() : nullptr;
    QPlatformNativeInterface* pni = QGuiApplication::platformNativeInterface();
    if (!topLevel || !pni)
        return nullptr;

    return pni->nativeResourceForWindow("surface", topLevel);
#else
    (void)widget;
    return nullptr;
#endif
}

} // namespace

ScreenPanelVulkan::ScreenPanelVulkan(MainWindow* parent) : ScreenPanel(parent)
{
    setAutoFillBackground(false);
    setAttribute(Qt::WA_NativeWindow);
    setAttribute(Qt::WA_NoSystemBackground);
    setAttribute(Qt::WA_PaintOnScreen);
    setAttribute(Qt::WA_KeyCompression, false);
    setFocusPolicy(Qt::StrongFocus);
    setMinimumSize(screenGetMinSize(1));

    logo = splashLogo.scaled(kLogoWidth * 2, kLogoWidth * 2).toImage().convertToFormat(QImage::Format_ARGB32);
    expiry.setSingleShot(true);
    connect(&expiry, &QTimer::timeout, this, &ScreenPanelVulkan::refreshScene);
}

ScreenPanelVulkan::~ScreenPanelVulkan()
{
    unwatchNativeWindow();
    clearScene();
    presenter.reset();
}

bool ScreenPanelVulkan::initialize(std::shared_ptr<VulkanPresenter::Device>& device)
{
    const auto windowInfo = getVulkanWindowInfo(this, true);
    if (!windowInfo.has_value())
        return false;

    windowType = windowInfo->type;
    activeDisplayConnection = windowInfo->display_connection;
    activeWindowHandle = windowInfo->window_handle;
    activeParentSurface = getWaylandTopLevelSurface(this);
    watchNativeWindow();

    presenter = std::make_unique<VulkanPresenter>(device, *windowInfo);
    presenter->setTraceWindow(mainWindow->getWindowID());
    deviceId = device.get();
    if (!presenter->valid())
    {
        presenter.reset();
        deviceId = nullptr;
        return false;
    }
    return true;
}

#if defined(WAYLAND_ENABLED) && !defined(_WIN32) && !defined(__APPLE__)
void ScreenPanelVulkan::suspendWaylandSurface()
{
    unwatchNativeWindow();
    clearScene();
    presenter.reset();
    deviceId = nullptr;
    activeDisplayConnection = nullptr;
    activeWindowHandle = nullptr;
    activeParentSurface = nullptr;
    recreatePending = false;
    parentCommitRequested = false;
    hide();
    destroy();
}
#endif

void ScreenPanelVulkan::clearScene()
{
    QMutexLocker lock(&sceneMutex);
    scene.reset();
}

bool ScreenPanelVulkan::hasSurfaceChanged()
{
    if (!presenter)
        return false;

    const auto current = getVulkanWindowInfo(this, false);
    if (!current.has_value()
        || current->type != windowType
        || current->display_connection != activeDisplayConnection
        || current->window_handle != activeWindowHandle)
        return true;

#if defined(WAYLAND_ENABLED) && !defined(_WIN32) && !defined(__APPLE__)
    if (windowType == WindowInfo::Type::Wayland && getWaylandTopLevelSurface(this) != activeParentSurface)
        return true;
#endif
    return false;
}

void ScreenPanelVulkan::watchNativeWindow()
{
    QWindow* handle = windowHandle();
    if (watchedWindow != handle)
    {
        if (watchedWindow)
            watchedWindow->removeEventFilter(this);
        if (screenChangedConnection)
            disconnect(screenChangedConnection);

        watchedWindow = handle;
        if (watchedWindow)
        {
            watchedWindow->installEventFilter(this);
            screenChangedConnection = connect(watchedWindow, &QWindow::screenChanged, this, [this](QScreen*)
            {
                setupScreenLayout();
            });
        }
    }

    QWindow* topLevel = window() ? window()->windowHandle() : nullptr;
    if (topLevel == handle)
        topLevel = nullptr;
    if (watchedTopLevelWindow != topLevel)
    {
        if (watchedTopLevelWindow)
            watchedTopLevelWindow->removeEventFilter(this);
        watchedTopLevelWindow = topLevel;
        if (watchedTopLevelWindow)
            watchedTopLevelWindow->installEventFilter(this);
    }
}

void ScreenPanelVulkan::unwatchNativeWindow()
{
    if (watchedWindow)
        watchedWindow->removeEventFilter(this);
    if (watchedTopLevelWindow)
        watchedTopLevelWindow->removeEventFilter(this);
    watchedWindow = nullptr;
    watchedTopLevelWindow = nullptr;
    if (screenChangedConnection)
        disconnect(screenChangedConnection);
}

void ScreenPanelVulkan::handleSurfaceActivity()
{
    if (!presenter)
        return;

    watchNativeWindow();
    if (hasSurfaceChanged())
    {
        clearScene();
        bool ready = isVisible() && window() && window()->isVisible();
#if defined(WAYLAND_ENABLED) && !defined(_WIN32) && !defined(__APPLE__)
        if (windowType == WindowInfo::Type::Wayland)
            ready = ready && getWaylandTopLevelSurface(this) != nullptr;
        else
#endif
            ready = ready && getVulkanWindowInfo(this, false).has_value();
        if (ready)
            scheduleRecreatePanel();
        return;
    }

#if defined(WAYLAND_ENABLED) && !defined(_WIN32) && !defined(__APPLE__)
    if (windowType == WindowInfo::Type::Wayland)
    {
        QWindow* topLevel = window() ? window()->windowHandle() : nullptr;
        if (!watchedWindow || !watchedWindow->isExposed() || !topLevel || !topLevel->isExposed())
        {
            clearScene();
            return;
        }
    }
#endif
    setupScreenLayout();
}

#if defined(WAYLAND_ENABLED) && !defined(_WIN32) && !defined(__APPLE__)
void ScreenPanelVulkan::commitWaylandParentSurface()
{
    if (!qApp || QThread::currentThread() != qApp->thread())
        return;
    if (!presenter || windowType != WindowInfo::Type::Wayland || failed.load(std::memory_order_acquire))
        return;
    if (!mainWindow || !mainWindow->isVisible() || !isVisible())
        return;
    if (hasSurfaceChanged())
        return;

    QWindow* parentWindow = mainWindow->windowHandle();
    QWindow* childWindow = windowHandle();
    if (!parentWindow || !parentWindow->isExposed() || !childWindow || !childWindow->isExposed())
        return;

    QPlatformNativeInterface* pni = QGuiApplication::platformNativeInterface();
    if (!pni)
        return;

    auto* parentSurface = static_cast<wl_surface*>(pni->nativeResourceForWindow("surface", parentWindow));
    if (!parentSurface || parentSurface != activeParentSurface)
        return;

    wl_display* display = getWaylandDisplay(parentWindow);
    if (!display || display != activeDisplayConnection)
        return;

    wl_surface_commit(parentSurface);
    wl_display_flush(display);
}
#endif

void ScreenPanelVulkan::scheduleRecreatePanel()
{
    if (recreatePending || failed.load(std::memory_order_acquire) || !mainWindow)
        return;

    recreatePending = true;
    QMetaObject::invokeMethod(mainWindow, [panel = QPointer<ScreenPanelVulkan>(this)]
    {
        if (!panel)
            return;
        panel->recreatePending = false;
        if (!panel->failed.load(std::memory_order_acquire) && panel->hasSurfaceChanged())
            panel->mainWindow->recreateVulkanPanel();
    }, Qt::QueuedConnection);
}

bool ScreenPanelVulkan::event(QEvent* event)
{
    const bool handled = ScreenPanel::event(event);
    switch (event->type())
    {
    case QEvent::ScreenChangeInternal:
#if QT_VERSION >= QT_VERSION_CHECK(6, 6, 0)
    case QEvent::DevicePixelRatioChange:
#endif
        setupScreenLayout();
        break;

    case QEvent::WinIdChange:
    case QEvent::Show:
        handleSurfaceActivity();
        break;

    case QEvent::Hide:
#if defined(WAYLAND_ENABLED) && !defined(_WIN32) && !defined(__APPLE__)
        if (windowType == WindowInfo::Type::Wayland)
            clearScene();
#endif
        break;

    default:
        break;
    }
    return handled;
}

bool ScreenPanelVulkan::eventFilter(QObject* watched, QEvent* event)
{
    if (watched == watchedWindow)
    {
        switch (event->type())
        {
        case QEvent::PlatformSurface:
            if (static_cast<QPlatformSurfaceEvent*>(event)->surfaceEventType()
                == QPlatformSurfaceEvent::SurfaceAboutToBeDestroyed)
                clearScene();
            else
                handleSurfaceActivity();
            break;

        case QEvent::Expose:
            handleSurfaceActivity();
            break;

        case QEvent::Resize:
#if QT_VERSION >= QT_VERSION_CHECK(6, 6, 0)
        case QEvent::DevicePixelRatioChange:
#endif
            setupScreenLayout();
            break;

        default:
            break;
        }
    }
    else if (watched == watchedTopLevelWindow && event->type() == QEvent::Expose)
    {
        handleSurfaceActivity();
    }
    return ScreenPanel::eventFilter(watched, event);
}

void ScreenPanelVulkan::setupScreenLayout()
{
    if (!presenter || width() <= 0 || height() <= 0)
    {
        clearScene();
        return;
    }

    ScreenPanel::setupScreenLayout();
    refreshScene();
}

void ScreenPanelVulkan::osdRenderItem(OSDItem* item)
{
    ScreenPanel::osdRenderItem(item);
    item->bitmap = item->bitmap.convertToFormat(QImage::Format_ARGB32);
}

void ScreenPanelVulkan::refreshScene()
{
    if (!presenter || width() <= 0 || height() <= 0 || hasSurfaceChanged())
    {
        clearScene();
        return;
    }

    qreal ratio = devicePixelRatioF();
    uint32_t pixelWidth = 0;
    uint32_t pixelHeight = 0;

#if defined(WAYLAND_ENABLED) && !defined(_WIN32) && !defined(__APPLE__)
    if (windowType == WindowInfo::Type::Wayland)
    {
        QWindow* handle = windowHandle();
        QWindow* topLevel = window() ? window()->windowHandle() : nullptr;
        if (!handle || !handle->isExposed() || !topLevel || !topLevel->isExposed())
        {
            clearScene();
            return;
        }

        // Wayland surfaces must be configured before any buffer is committed,
        // and buffer pixel dimensions must be an exact multiple of wl_surface buffer scale.
        ratio = handle->devicePixelRatio();
        const QSize logicalSize = handle->size();
        if (ratio <= 0.0 || logicalSize.width() <= 0 || logicalSize.height() <= 0)
        {
            clearScene();
            return;
        }

        const int intScale = qRound(ratio);
        if (intScale >= 1 && std::abs(ratio - static_cast<qreal>(intScale)) < 1e-4)
        {
            pixelWidth = static_cast<uint32_t>(logicalSize.width()) * static_cast<uint32_t>(intScale);
            pixelHeight = static_cast<uint32_t>(logicalSize.height()) * static_cast<uint32_t>(intScale);
        }
        else
        {
            pixelWidth = static_cast<uint32_t>(std::max(1, qRound(logicalSize.width() * ratio)));
            pixelHeight = static_cast<uint32_t>(std::max(1, qRound(logicalSize.height() * ratio)));
        }
    }
    else
#endif
    {
        pixelWidth = static_cast<uint32_t>(std::max(1, qRound(width() * ratio)));
        pixelHeight = static_cast<uint32_t>(std::max(1, qRound(height() * ratio)));
    }

    // Touch uses the same logical matrices. Scale all six coefficients,
    // including translation, for the swapchain's physical pixel coordinates.
    auto next = std::make_shared<Scene>();
    next->revision = ++sceneRevision;
    next->width = pixelWidth;
    next->height = pixelHeight;
    next->ratio = static_cast<float>(ratio);
    for (int i = 0; i < numScreens; i++)
    {
        Screen screen {screenKind[i], {nullptr, SoftwareFrame::Width, SoftwareFrame::Height, {}, filter, true}};
        for (int j = 0; j < 6; j++)
            screen.layer.transform[j] = screenMatrix[i][j] * next->ratio;
        next->screens.push_back(screen);
    }

    osdUpdate();
    next->splash.push_back({logo, splashPos[3], 0.5f});
    for (int i = 0; i < 3; i++)
        next->splash.push_back({splashText[i].bitmap, splashPos[i], 1.0f});

    int y = kOSDMargin;
    for (const auto& item : osdItems)
    {
        if (y >= height()) break;
        next->messages.push_back({item.bitmap, QPoint(kOSDMargin, y), 1.0f});
        y += item.bitmap.height();
    }
    if (!osdItems.empty())
    {
        const auto remaining = osdItems.front().timestamp + kOSDDuration + 1 - QDateTime::currentMSecsSinceEpoch();
        expiry.start(static_cast<int>(std::clamp<qint64>(remaining, 1, kOSDDuration + 1)));
    }
    else
        expiry.stop();

    QMutexLocker lock(&sceneMutex);
    scene = std::move(next);
}

void ScreenPanelVulkan::drawScreen()
{
    presentFrame();
}

bool ScreenPanelVulkan::prepareFrame()
{
    if (failed.load(std::memory_order_acquire) || !presenter) return false;
    const auto result = presenter->prepareFrame();
    if (result == VulkanPresenter::Result::Failed)
        requestFallback();
    return result == VulkanPresenter::Result::Presented;
}

// The versions have to describe the same contents which buildLayers() is going to use.
bool ScreenPanelVulkan::getContentVersions(DuplicateFramePolicy::Frame& frame)
{
    auto& gpu = emuInstance->getNDS()->GPU;
    FrameContent content;
    if (!gpu.GetFrameContent(content))
        return false;
    frame.live3D = content.Screens3D;
    frame.sceneFollows = content.SceneFollows;

    VulkanFrameSource source;
    if (presenter && GetVulkanFrameSource(gpu.GetRenderer(), source) && presenter->accepts(source))
        return GetVulkanContentVersions(gpu.GetRenderer(), frame.screens);

    SoftwareFrame pixels;
    if (!(gpu.IsPublishingDrawingFrame() ? gpu.GetDrawingSoftwareFrame(pixels) : gpu.GetSoftwareFrame(pixels)))
        return false;
    for (unsigned i = 0; i < 2; i++)
    {
        if (frame.visible & (1u << i))
            frame.screens[i] = pixelVersions.Update(i, pixels.planes[i], SoftwareFrame::StrideBytes * SoftwareFrame::Height);
    }
    return true;
}

bool ScreenPanelVulkan::skipDuplicateFrame()
{
    DuplicateFramePolicy::Frame frame;
    {
        QMutexLocker lock(&sceneMutex);
        if (!scene) return false;
        frame.window = scene->revision;
        for (const auto& screen : scene->screens)
            frame.visible |= 1u << screen.plane;
    }
    if (failed.load(std::memory_order_acquire) || !presenter || !emuInstance->emuIsActive() || !getContentVersions(frame))
        return false;
    frame.force = presenter->needsPresent();

    const auto decision = duplicates.Consider(frame);
    if (LatencyTrace::Enabled())
    {
        const auto frameID = emuInstance->getNDS()->GPU.GetPresentationFrameId();
        LatencyTrace::Mark("vk.duplicate.checked", duplicates.ChangedScreens() | (frame.live3D << 2)
                           | (frame.sceneFollows ? 16 : 0) | (frame.force ? 32 : 0));
        if (decision == DuplicateFramePolicy::Decision::Duplicate)
            LatencyTrace::Mark("vk.duplicate.skipped", frameID);
        else if (decision == DuplicateFramePolicy::Decision::Deferred)
            LatencyTrace::Mark("vk.duplicate.deferred", frameID);
    }
    return decision != DuplicateFramePolicy::Decision::Present;
}

bool ScreenPanelVulkan::buildLayers(VulkanPresenter::BatchItem& item)
{
    if (failed.load(std::memory_order_acquire) || !presenter) return false;

    {
        QMutexLocker lock(&sceneMutex);
        submittedScene = scene;
    }
    const auto& current = submittedScene;
    if (!current) return false;

    layers.clear();
    auto append = [&](const Overlay& overlay)
    {
        const QImage& image = overlay.image;
        if (image.isNull()) return;
        const float scale = current->ratio * overlay.scale;
        layers.push_back({
            image.constBits(), uint32_t(image.width()), uint32_t(image.height()),
            {scale, 0, 0, scale, overlay.position.x() * current->ratio, overlay.position.y() * current->ratio},
            false, false
        });
    };

    if (emuInstance->emuIsActive())
    {
        // Resolving CPU planes can wait for the producer. Use the image on
        // the shared queue directly whenever this presenter can consume it.
        auto& gpu = emuInstance->getNDS()->GPU;
        const auto frameID = gpu.GetPresentationFrameId();
        const bool early = gpu.IsPublishingDrawingFrame();
        SoftwareFrame frame;
        const bool available = frameID && GetVulkanFrameSource(gpu.GetRenderer(), submittedSource);
        const bool direct = available && presenter->accepts(submittedSource);
        if (!direct)
            submittedSource = {};
#ifdef MELONDS_VULKAN_PROBE
        SetVulkanProbeFrame(frameID);
#endif
        if (direct || (early ? gpu.GetDrawingSoftwareFrame(frame) : gpu.GetSoftwareFrame(frame)))
        {
            LatencyTrace::Mark("vk.frame", frameID);
            if (direct)
                rejectionReported = false;
            else if (frameID)
                reportPixelFallback(available);
            for (const auto& screen : current->screens)
            {
                auto layer = screen.layer;
                if (direct)
                {
                    layer.source = &submittedSource;
                    layer.sourceLayer = screen.plane;
                }
                else
                    layer.pixels = frame.planes[screen.plane];
                layers.push_back(layer);
            }
        }
        else if (frameID || early)
        {
            // A published pair that cannot be resolved must not replace the
            // last image with a blank presentation. Before the first pair,
            // clearing the new swapchain and showing the OSD is intentional.
            submittedScene.reset();
            return false;
        }
    }
    else
    {
        for (const auto& overlay : current->splash)
            append(overlay);
    }

    for (const auto& overlay : current->messages)
        append(overlay);

    item = {presenter.get(), current->width, current->height, layers.data(), layers.size(), VulkanPresenter::Result::Skipped};
    return true;
}

// The pixels only have the native resolution, so say so if a Vulkan renderer could have done better.
void ScreenPanelVulkan::reportPixelFallback(bool rejected)
{
    if (rejected && !rejectionReported)
    {
        rejectionReported = true;
        emuInstance->osdAddMessage(0xFFA0A0, "Vulkan image unavailable, using native resolution");
    }
    if (LatencyTrace::Enabled() && VulkanRendererLevel(emuInstance->getNDS()->GPU.GetRenderer()))
        LatencyTrace::Mark(rejected ? "vk.source.rejected" : "vk.source.incomplete", mainWindow->getWindowID());
}

VulkanPresenter::Result ScreenPanelVulkan::presentFrame()
{
    VulkanPresenter::BatchItem item;
    if (!buildLayers(item))
    {
        duplicates.Finish(false);
        return VulkanPresenter::Result::Skipped;
    }
    const auto result = presenter->present(item.width, item.height, item.layers, item.count);
    finishPresent(result);
    return result;
}

void ScreenPanelVulkan::presentWindows(ScreenPanelVulkan** panels, size_t count)
{
    // During device-loss recovery an old panel may still be waiting for
    // fallback. Never put images from two devices in the same queue call.
    const VulkanPresenter::Device* sharedDevice = nullptr;
    for (size_t i = 0; i < count; i++)
    {
        const auto* id = panels[i]->deviceId;
        if (!id) continue;
        if (!sharedDevice)
            sharedDevice = id;
        else if (id != sharedDevice)
        {
            for (size_t j = 0; j < count; j++) panels[j]->drawScreen();
            return;
        }
    }

    VulkanPresenter::BatchItem items[kMaxWindows];
    size_t ready = 0;
    for (size_t i = 0; i < count; i++)
    {
        if (panels[i]->buildLayers(items[ready]))
            panels[ready++] = panels[i];
        else
            panels[i]->duplicates.Finish(false);
    }
    if (!ready) return;

    if (ready == 1)
    {
        auto& item = items[0];
        item.result = item.presenter->present(item.width, item.height, item.layers, item.count);
    }
    else
    {
        LatencyTrace::Mark("vk.batch.begin", ready);
        VulkanPresenter::presentBatch(items, ready);
        LatencyTrace::Mark("vk.batch.end", ready);
    }
    for (size_t i = 0; i < ready; i++)
        panels[i]->finishPresent(items[i].result);
}

void ScreenPanelVulkan::finishPresent(VulkanPresenter::Result result)
{
    layers.clear();
    submittedSource = {};
    submittedScene.reset();
    duplicates.Finish(result == VulkanPresenter::Result::Presented);
    if (LatencyTrace::Enabled())
    {
        const int window = mainWindow->getWindowID();
        switch (result)
        {
        case VulkanPresenter::Result::Presented:
            if (!tracePresenterReported)
            {
                LatencyTrace::Mark("vk.trace.window_ids", 1);
                LatencyTrace::Mark("video.presenter.vulkan", window);
                tracePresenterReported = true;
            }
            LatencyTrace::Mark("vk.presented", window);
            break;
        case VulkanPresenter::Result::Skipped:
            LatencyTrace::Mark("vk.skipped", window);
            break;
        case VulkanPresenter::Result::Failed:
            LatencyTrace::Mark("vk.failed", window);
            break;
        }
    }
    if (result == VulkanPresenter::Result::Failed)
        requestFallback();
#if defined(WAYLAND_ENABLED) && !defined(_WIN32) && !defined(__APPLE__)
    else if (result == VulkanPresenter::Result::Presented && !parentCommitRequested
             && windowType == WindowInfo::Type::Wayland)
    {
        parentCommitRequested = true;
        // On Wayland, a newly attached subsurface may remain unmapped until its
        // parent surface commits once after the child has a buffer. In fullscreen,
        // Qt can clip QWidget::update(), so commit the exposed parent directly.
        QMetaObject::invokeMethod(mainWindow, [panel = QPointer<ScreenPanelVulkan>(this)]
        {
            if (panel)
                panel->commitWaylandParentSurface();
        }, Qt::QueuedConnection);
    }
#endif
}

void ScreenPanelVulkan::requestFallback()
{
    if (failed.exchange(true, std::memory_order_acq_rel)) return;
    // Replacing or closing this panel cancels its fallback request.
    QMetaObject::invokeMethod(mainWindow, [panel = QPointer<ScreenPanelVulkan>(this)]
    {
        if (panel) panel->mainWindow->fallbackFromVulkan();
    }, Qt::QueuedConnection);
}
