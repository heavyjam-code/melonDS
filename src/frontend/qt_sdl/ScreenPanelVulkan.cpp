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
#include <QDateTime>
#include <QPointer>

#include "EmuInstance.h"
#include "LatencyTrace.h"
#include "SoftwareFrame.h"

using namespace melonDS;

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

bool ScreenPanelVulkan::initialize(std::shared_ptr<VulkanPresenter::Device>& device)
{
    presenter = std::make_unique<VulkanPresenter>(device, reinterpret_cast<void*>(winId()));
    return presenter->valid();
}

bool ScreenPanelVulkan::event(QEvent* event)
{
    const bool handled = ScreenPanel::event(event);
    if (event->type() == QEvent::ScreenChangeInternal
#if QT_VERSION >= QT_VERSION_CHECK(6, 6, 0)
        || event->type() == QEvent::DevicePixelRatioChange
#endif
        )
        setupScreenLayout();
    return handled;
}

void ScreenPanelVulkan::setupScreenLayout()
{
    if (width() <= 0 || height() <= 0)
    {
        QMutexLocker lock(&sceneMutex);
        scene.reset();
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
    if (width() <= 0 || height() <= 0) return;

    // Touch uses the same logical matrices. Scale all six coefficients,
    // including translation, for the swapchain's physical pixel coordinates.
    auto next = std::make_shared<Scene>();
    const qreal ratio = devicePixelRatioF();
    next->width = qRound(width() * ratio);
    next->height = qRound(height() * ratio);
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
    if (failed) return;
    std::shared_ptr<const Scene> current;

    {
        QMutexLocker lock(&sceneMutex);
        current = scene;
    }
    if (!current) return;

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
        // The completed pair stays pinned by the core while paused. During
        // gameplay the presenter copies it before the next guest frame runs.
        SoftwareFrame frame;
        if (emuInstance->getNDS()->GPU.GetSoftwareFrame(frame))
        {
            LatencyTrace::Mark("vk.frame", frame.id);
            for (const auto& screen : current->screens)
            {
                auto layer = screen.layer;
                layer.pixels = frame.planes[screen.plane];
                layers.push_back(layer);
            }
        }
    }
    else
    {
        for (const auto& overlay : current->splash)
            append(overlay);
    }

    for (const auto& overlay : current->messages)
        append(overlay);

    finishPresent(presenter->present(current->width, current->height, layers.data(), layers.size()));
}

void ScreenPanelVulkan::finishPresent(VulkanPresenter::Result result)
{
    layers.clear();
    if (LatencyTrace::Enabled())
    {
        const int window = mainWindow->getWindowID();
        switch (result)
        {
        case VulkanPresenter::Result::Presented:
            if (!tracePresenterReported)
            {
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
}

void ScreenPanelVulkan::requestFallback()
{
    if (failed) return;
    failed = true;
    // Replacing or closing this panel cancels its fallback request.
    QMetaObject::invokeMethod(mainWindow, [panel = QPointer<ScreenPanelVulkan>(this)]
    {
        if (panel) panel->mainWindow->fallbackFromVulkan();
    }, Qt::QueuedConnection);
}
