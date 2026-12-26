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

#include "Screen.h"
#include "VulkanDeviceView.h"

#include <vector>

class ScreenPanelVulkan final : public ScreenPanel
{
public:
    explicit ScreenPanelVulkan(MainWindow* parent);

    bool initialize(std::shared_ptr<VulkanPresenter::Device>& device);
    void refreshScene();
    void drawScreen() override;
    bool prepareFrame();
    VulkanPresenter::Result presentFrame();
    static void presentWindows(ScreenPanelVulkan** panels, size_t count);

private:
    QPaintEngine* paintEngine() const override { return nullptr; }
    void paintEvent(QPaintEvent*) override {}
    bool event(QEvent* event) override;
    void setupScreenLayout() override;
    void osdRenderItem(OSDItem* item) override;
    bool buildLayers(VulkanPresenter::BatchItem& item);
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

    std::unique_ptr<VulkanPresenter> presenter;
    // The presenter owns the device. Use its identity only for batching.
    const VulkanPresenter::Device* deviceId = nullptr;
    VulkanFrameSource submittedSource;
    std::shared_ptr<const Scene> submittedScene;
    std::vector<VulkanPresenter::Layer> layers;
    bool failed = false;
    bool rejectionReported = false;
};

#endif // SCREENPANELVULKAN_H
