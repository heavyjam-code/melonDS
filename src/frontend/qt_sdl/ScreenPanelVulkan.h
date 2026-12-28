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

#ifndef SCREENPANELVULKAN_H
#define SCREENPANELVULKAN_H

#include "DuplicateFramePolicy.h"
#include "Screen.h"
#include "VulkanDeviceView.h"

#include <atomic>
#include <QMetaObject>
#include <QPointer>
#include <QWindow>
#include <vector>

class ScreenPanelVulkan final : public ScreenPanel
{
public:
    explicit ScreenPanelVulkan(MainWindow* parent);
    ~ScreenPanelVulkan() override;

    bool initialize(std::shared_ptr<VulkanPresenter::Device>& device);
    bool isWayland() const { return windowType == WindowInfo::Type::Wayland; }
#if defined(WAYLAND_ENABLED) && !defined(_WIN32) && !defined(__APPLE__)
    void suspendWaylandSurface();
#endif
    void refreshScene();
    void drawScreen() override;
    bool prepareFrame();
    // Whether to leave out the current guest frame, see DuplicateFramePolicy. If not, it has
    // to be presented right after this. Frames which should be displayed in any case, like
    // while paused, can be presented without asking.
    bool skipDuplicateFrame();
    VulkanPresenter::Result presentFrame();
    static void presentWindows(ScreenPanelVulkan** panels, size_t count);

private:
    QPaintEngine* paintEngine() const override { return nullptr; }
    void paintEvent(QPaintEvent*) override {}
    bool event(QEvent* event) override;
    bool eventFilter(QObject* watched, QEvent* event) override;
    void setupScreenLayout() override;
    void osdRenderItem(OSDItem* item) override;
    void clearScene();
    void watchNativeWindow();
    void unwatchNativeWindow();
    bool hasSurfaceChanged();
    void handleSurfaceActivity();
    void scheduleRecreatePanel();
#if defined(WAYLAND_ENABLED) && !defined(_WIN32) && !defined(__APPLE__)
    void commitWaylandParentSurface();
#endif
    bool buildLayers(VulkanPresenter::BatchItem& item);
    bool getContentVersions(melonDS::DuplicateFramePolicy::Frame& frame);
    void reportPixelFallback(bool rejected);
    void finishPresent(VulkanPresenter::Result result);
    void requestFallback();

    struct Screen
    {
        int plane;
        VulkanPresenter::Layer layer;
    };

    struct Overlay
    {
        QImage image;
        QPoint position;
        float scale;
    };

    // Constructed on the GUI thread. No QWidget or QPixmap access is needed
    // when the emulation thread consumes this snapshot.
    struct Scene
    {
        uint64_t revision;
        uint32_t width, height;
        float ratio;
        std::vector<Screen> screens;
        std::vector<Overlay> splash;
        std::vector<Overlay> messages;
    };

    QImage logo;
    QTimer expiry;
    QMutex sceneMutex;
    std::shared_ptr<const Scene> scene;
    uint64_t sceneRevision = 0; // GUI thread only

    std::unique_ptr<VulkanPresenter> presenter;
    // The presenter owns the device. Use its identity only for batching.
    const VulkanPresenter::Device* deviceId = nullptr;
    WindowInfo::Type windowType = WindowInfo::Type::Surfaceless;
    void* activeDisplayConnection = nullptr;
    void* activeWindowHandle = nullptr;
    void* activeParentSurface = nullptr;
    QPointer<QWindow> watchedWindow;
    QPointer<QWindow> watchedTopLevelWindow;
    QMetaObject::Connection screenChangedConnection;
    bool recreatePending = false;
    VulkanFrameSource submittedSource;
    std::shared_ptr<const Scene> submittedScene;
    std::vector<VulkanPresenter::Layer> layers;
    melonDS::DuplicateFramePolicy duplicates;
    melonDS::PixelVersions pixelVersions;
    std::atomic<bool> failed {false};
    bool rejectionReported = false;
    bool parentCommitRequested = false;
};

#endif // SCREENPANELVULKAN_H
