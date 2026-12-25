#pragma once

#include <nvn/nvn.h>

namespace nvn {
    class Texture;
}

namespace nvn_hooks {
    using PresentCallback = void (*)(NVNqueue *queue, NVNwindow *window, int texture_index);

    // Called right after nvnWindowAcquireTexture returns, with the acquired
    // swapchain image. At that instant the image is idle and its contents are
    // the last frame that was displayed from it.
    using AcquireCallback = void (*)(NVNwindow *window, int texture_index, const nvn::Texture *texture);
    auto InstallAcquireCallback(AcquireCallback cb) -> void;

    // Called for every NVN texture the game creates (probe aid).
    using TextureInitCallback = void (*)(NVNtexture *texture);
    auto InstallTextureInitCallback(TextureInitCallback cb) -> void;

    // Texture binding trace: which texture is used for which draw.
    using RegTexCallback  = void (*)(NVNtexturePool *pool, int index, const NVNtexture *texture);
    using SetPoolCallback = void (*)(NVNtexturePool *pool);
    using BindTexCallback = void (*)(NVNtexturePool *pool, unsigned long long handle);
    auto InstallTextureTrace(RegTexCallback reg, SetPoolCallback setpool, BindTexCallback bind) -> void;

    auto InstallHooks(PresentCallback on_present) -> bool;

    // A present callback that runs even when Config::enableImGUI is off, and
    // before the ImGui callback (so captures exclude the overlay).
    auto InstallAlwaysPresent(PresentCallback on_present) -> void;

    auto LoadCppProcsOnce() -> void;

    auto GetDevice() -> NVNdevice *;
    auto GetQueue() -> NVNqueue *;
    auto GetCommandBuffer() -> NVNcommandBuffer *;
    auto GetDeviceGetProcAddress() -> PFNNVNDEVICEGETPROCADDRESSPROC;

    auto GetCropWidth() -> int;
    auto GetCropHeight() -> int;

    auto GetSwapchainTextureCount() -> int;
    auto GetSwapchainTextureForBackend(int index) -> const nvn::Texture *;
    auto GetSwapchainTextureSize(int index, int *out_w, int *out_h) -> bool;
}