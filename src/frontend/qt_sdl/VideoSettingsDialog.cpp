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

#include <QFileDialog>
#include <QtGlobal>

#include "types.h"
#include "Platform.h"
#include "Config.h"
#include "GPU.h"
#include "main.h"
#include "ScreenDisplayBackend.h"

#include "VideoSettingsDialog.h"
#include "ui_VideoSettingsDialog.h"


VideoSettingsDialog* VideoSettingsDialog::currentDlg = nullptr;

void VideoSettingsDialog::updateControls()
{
    auto& cfg = emuInstance->getGlobalConfig();
    int renderer = cfg.GetInt("3D.Renderer");
    auto backend = GetScreenDisplayBackend(cfg);

    bool softwareRenderer = renderer == renderer3D_Software;
    ui->lblDisplayBackend->setEnabled(softwareRenderer);
    ui->cbxDisplayBackend->setEnabled(softwareRenderer);
    ui->cbxDisplayBackend->setCurrentIndex(ui->cbxDisplayBackend->findData(static_cast<int>(backend)));
    updateVSyncControls(backend == ScreenDisplayBackend::OpenGL);
    bool vulkanDisplay = softwareRenderer && backend == ScreenDisplayBackend::Vulkan;
    ui->grpVulkanOptions->setEnabled(vulkanDisplay);
    bool vulkan3DAvailable = vulkanDisplay && ui->cbVulkan2D->isChecked();
    ui->cbVulkan3D->setEnabled(vulkan3DAvailable);
    bool vulkanScaleAvailable = vulkan3DAvailable && ui->cbVulkan3D->isChecked();
    ui->lblVulkanResolution->setEnabled(vulkanScaleAvailable);
    ui->cbxVulkanResolution->setEnabled(vulkanScaleAvailable);
    ui->cbSoftwareThreaded->setEnabled(softwareRenderer);
    ui->cbxGLResolution->setEnabled(!softwareRenderer);
#ifdef OGLRENDERER_ENABLED
    ui->cbBetterPolygons->setEnabled(renderer == renderer3D_OpenGL);
    ui->cbxComputeHiResCoords->setEnabled(renderer == renderer3D_OpenGLCompute);
#endif
}

VideoSettingsDialog::VideoSettingsDialog(QWidget* parent) : QDialog(parent), ui(new Ui::VideoSettingsDialog)
{
    ui->setupUi(this);
    setAttribute(Qt::WA_DeleteOnClose);

    emuInstance = ((MainWindow*)parent)->getEmuInstance();

    auto& cfg = emuInstance->getGlobalConfig();
    oldRenderer = cfg.GetInt("3D.Renderer");
    oldGLDisplay = cfg.GetBool("Screen.UseGL");
    oldVulkanDisplay = cfg.GetBool("Screen.UseVulkan");
    oldVulkanScale = cfg.GetInt("3D.Vulkan.ScaleFactor");
    oldVSync = cfg.GetBool("Screen.VSync");
    oldVSyncInterval = cfg.GetInt("Screen.VSyncInterval");
    oldSoftThreaded = cfg.GetBool("3D.Soft.Threaded");
    oldGLScale = cfg.GetInt("3D.GL.ScaleFactor");
    oldGLBetterPolygons = cfg.GetBool("3D.GL.BetterPolygons");
    oldHiresCoordinates = cfg.GetBool("3D.GL.HiresCoordinates");

    grp3DRenderer = new QButtonGroup(this);
    grp3DRenderer->addButton(ui->rb3DSoftware, renderer3D_Software);
#ifdef OGLRENDERER_ENABLED
    grp3DRenderer->addButton(ui->rb3DOpenGL,   renderer3D_OpenGL);
    grp3DRenderer->addButton(ui->rb3DCompute,  renderer3D_OpenGLCompute);
#else
    ui->rb3DOpenGL->setEnabled(false);
    ui->rb3DCompute->setEnabled(false);
    ui->cbBetterPolygons->setEnabled(false);
    ui->cbxComputeHiResCoords->setEnabled(false);
#endif
#if QT_VERSION < QT_VERSION_CHECK(5, 15, 0)
    connect(grp3DRenderer, SIGNAL(buttonClicked(int)), this, SLOT(onChange3DRenderer(int)));
#else
    connect(grp3DRenderer, SIGNAL(idClicked(int)), this, SLOT(onChange3DRenderer(int)));
#endif
    grp3DRenderer->button(oldRenderer)->setChecked(true);

#ifdef __APPLE__
    ui->rb3DCompute->setEnabled(false);
#endif

    ui->cbxDisplayBackend->addItem(tr("Native"), static_cast<int>(ScreenDisplayBackend::Native));
    ui->cbxDisplayBackend->addItem(tr("OpenGL"), static_cast<int>(ScreenDisplayBackend::OpenGL));
#ifdef VULKAN_ENABLED
    ui->cbxDisplayBackend->addItem(tr("Vulkan (experimental)"), static_cast<int>(ScreenDisplayBackend::Vulkan));
    ui->cbxDisplayBackend->setToolTip(tr("Vulkan display is experimental. If Vulkan cannot start, melonDS uses the native display."));
#else
    ui->grpVulkanOptions->hide();
#endif

    auto bindVulkanOption = [this, &cfg](QCheckBox* option, const char* key, bool& oldValue)
    {
        oldValue = cfg.GetBool(key);
        option->setChecked(oldValue);
        connect(option, &QCheckBox::clicked, this, [this, key](bool checked)
        {
            emuInstance->getGlobalConfig().SetBool(key, checked);
            updateControls();
            emit updateVideoSettings(false);
        });
    };
    bindVulkanOption(ui->cbVulkanEarlyPresent, "Screen.VulkanEarlyPresent", oldVulkanEarlyPresent);
    bindVulkanOption(ui->cbVulkanFramePacing, "Screen.VulkanFramePacing", oldVulkanFramePacing);
    bindVulkanOption(ui->cbVulkanSkipDuplicateFrames, "Screen.VulkanSkipDuplicateFrames", oldVulkanSkipDuplicateFrames);
    bindVulkanOption(ui->cbVulkan2D, "Screen.Vulkan2D", oldVulkan2D);
    bindVulkanOption(ui->cbVulkan3D, "Screen.Vulkan3D", oldVulkan3D);

    for (int scale : {1, 2, 4, 8})
        ui->cbxVulkanResolution->addItem(tr("%1× (%2×%3)").arg(scale).arg(256 * scale).arg(192 * scale), scale);
    ui->cbxVulkanResolution->setCurrentIndex(ui->cbxVulkanResolution->findData(oldVulkanScale));
    connect(ui->cbxVulkanResolution, qOverload<int>(&QComboBox::activated), this, [this](int index)
    {
        auto& cfg = emuInstance->getGlobalConfig();
        const int scale = ui->cbxVulkanResolution->itemData(index).toInt();
        if (scale == cfg.GetInt("3D.Vulkan.ScaleFactor"))
            return;
        cfg.SetInt("3D.Vulkan.ScaleFactor", scale);
        changedVulkanScale = true;
        emit updateVideoSettings(false);
    });

    ui->cbVSync->setChecked(oldVSync != 0);
    ui->sbVSyncInterval->setValue(oldVSyncInterval);

    ui->cbSoftwareThreaded->setChecked(oldSoftThreaded);

    for (int i = 1; i <= 16; i++)
        ui->cbxGLResolution->addItem(QString("%1x native (%2x%3)").arg(i).arg(256*i).arg(192*i));
    ui->cbxGLResolution->setCurrentIndex(oldGLScale-1);

    ui->cbBetterPolygons->setChecked(oldGLBetterPolygons != 0);
    ui->cbxComputeHiResCoords->setChecked(oldHiresCoordinates != 0);

    updateControls();
}

VideoSettingsDialog::~VideoSettingsDialog()
{
    delete ui;
}

void VideoSettingsDialog::on_VideoSettingsDialog_accepted()
{
    Config::Save();

    closeDlg();
}

void VideoSettingsDialog::on_VideoSettingsDialog_rejected()
{
    if (!((MainWindow*)parent())->getEmuInstance())
    {
        closeDlg();
        return;
    }

    auto& cfg = emuInstance->getGlobalConfig();
    auto previousBackend = GetScreenDisplayBackend(cfg);
    cfg.SetInt("3D.Renderer", oldRenderer);
    cfg.SetBool("Screen.UseGL", oldGLDisplay);
    cfg.SetBool("Screen.UseVulkan", oldVulkanDisplay);
    cfg.SetBool("Screen.VulkanEarlyPresent", oldVulkanEarlyPresent);
    cfg.SetBool("Screen.VulkanFramePacing", oldVulkanFramePacing);
    cfg.SetBool("Screen.VulkanSkipDuplicateFrames", oldVulkanSkipDuplicateFrames);
    cfg.SetBool("Screen.Vulkan2D", oldVulkan2D);
    cfg.SetBool("Screen.Vulkan3D", oldVulkan3D);
    cfg.SetInt("3D.Vulkan.ScaleFactor", oldVulkanScale);
    cfg.SetBool("Screen.VSync", oldVSync);
    cfg.SetInt("Screen.VSyncInterval", oldVSyncInterval);
    cfg.SetBool("3D.Soft.Threaded", oldSoftThreaded);
    cfg.SetInt("3D.GL.ScaleFactor", oldGLScale);
    cfg.SetBool("3D.GL.BetterPolygons", oldGLBetterPolygons);
    cfg.SetBool("3D.GL.HiresCoordinates", oldHiresCoordinates);

    // The modeless dialog can be open when another action saves a live preview.
    if (changedVulkanScale)
        Config::Save();

    emit updateVideoSettings(previousBackend != GetScreenDisplayBackend(cfg));

    closeDlg();
}

void VideoSettingsDialog::updateVSyncControls(bool hasOpenGL)
{
    bool hasVSyncInterval = hasOpenGL && ui->cbVSync->isChecked();
    ui->cbVSync->setEnabled(hasOpenGL);
    ui->lblVSyncInterval->setEnabled(hasVSyncInterval);
    ui->sbVSyncInterval->setEnabled(hasVSyncInterval);
}

void VideoSettingsDialog::onChange3DRenderer(int renderer)
{
    auto& cfg = emuInstance->getGlobalConfig();
    auto previousBackend = GetScreenDisplayBackend(cfg);
    cfg.SetInt("3D.Renderer", renderer);

    updateControls();

    emit updateVideoSettings(previousBackend != GetScreenDisplayBackend(cfg));
}

void VideoSettingsDialog::on_cbxDisplayBackend_activated(int index)
{
    auto& cfg = emuInstance->getGlobalConfig();
    auto previousBackend = GetScreenDisplayBackend(cfg);
    auto backend = static_cast<ScreenDisplayBackend>(ui->cbxDisplayBackend->itemData(index).toInt());
    if (backend == previousBackend)
        return;

#ifdef VULKAN_ENABLED
    cfg.SetBool("Screen.UseVulkan", backend == ScreenDisplayBackend::Vulkan);
#endif
    if (backend != ScreenDisplayBackend::Vulkan)
        cfg.SetBool("Screen.UseGL", backend == ScreenDisplayBackend::OpenGL);

    updateControls();

    emit updateVideoSettings(previousBackend != GetScreenDisplayBackend(cfg));
}

void VideoSettingsDialog::on_cbVSync_stateChanged(int state)
{
    auto& cfg = emuInstance->getGlobalConfig();
    cfg.SetBool("Screen.VSync", state != 0);
    updateVSyncControls(GetScreenDisplayBackend(cfg) == ScreenDisplayBackend::OpenGL);

    emit updateVideoSettings(false);
}

void VideoSettingsDialog::on_sbVSyncInterval_valueChanged(int val)
{
    auto& cfg = emuInstance->getGlobalConfig();
    cfg.SetInt("Screen.VSyncInterval", val);

    emit updateVideoSettings(false);
}

void VideoSettingsDialog::on_cbSoftwareThreaded_stateChanged(int state)
{
    auto& cfg = emuInstance->getGlobalConfig();
    cfg.SetBool("3D.Soft.Threaded", (state != 0));

    emit updateVideoSettings(false);
}

void VideoSettingsDialog::on_cbxGLResolution_currentIndexChanged(int idx)
{
    // prevent a spurious change
    if (ui->cbxGLResolution->count() < 16) return;

    auto& cfg = emuInstance->getGlobalConfig();
    cfg.SetInt("3D.GL.ScaleFactor", idx+1);

    emit updateVideoSettings(false);
}

void VideoSettingsDialog::on_cbBetterPolygons_stateChanged(int state)
{
    auto& cfg = emuInstance->getGlobalConfig();
    cfg.SetBool("3D.GL.BetterPolygons", (state != 0));

    emit updateVideoSettings(false);
}

void VideoSettingsDialog::on_cbxComputeHiResCoords_stateChanged(int state)
{
    auto& cfg = emuInstance->getGlobalConfig();
    cfg.SetBool("3D.GL.HiresCoordinates", (state != 0));

    emit updateVideoSettings(false);
}
