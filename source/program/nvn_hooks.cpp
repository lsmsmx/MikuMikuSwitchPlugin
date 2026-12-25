#include "nvn_hooks.hpp"
#include "Config.hpp"

#include <array>
#include <algorithm>
#include <cstdint>
#include <cstring>

#include "lib.hpp"

#define PRINT_LINE(...)

#include <nvn/nvn.h>
#include <nvn/nvn_Cpp.h>
#include <nvn/nvn_CppFuncPtrImpl.h>

extern "C" auto nvnBootstrapLoader(const char *) -> PFNNVNGENERICFUNCPTRPROC;

namespace nvn_hooks {
    namespace {
        using NvnDeviceGetProcAddressFn     = PFNNVNDEVICEGETPROCADDRESSPROC;
        using NvnQueuePresentTextureFn      = PFNNVNQUEUEPRESENTTEXTUREPROC;
        using NvnCommandBufferInitializeFn  = PFNNVNCOMMANDBUFFERINITIALIZEPROC;
        using NvnWindowBuilderSetTexturesFn = PFNNVNWINDOWBUILDERSETTEXTURESPROC;
        using NvnWindowSetCropFn            = PFNNVNWINDOWSETCROPPROC;
        using NvnWindowAcquireTextureFn     = PFNNVNWINDOWACQUIRETEXTUREPROC;
        using NvnTextureInitializeFn        = PFNNVNTEXTUREINITIALIZEPROC;
        using RegisterTextureFn             = PFNNVNTEXTUREPOOLREGISTERTEXTUREPROC;
        using SetTexturePoolFn              = PFNNVNCOMMANDBUFFERSETTEXTUREPOOLPROC;
        using BindTextureFn                 = PFNNVNCOMMANDBUFFERBINDTEXTUREPROC;

        PresentCallback g_on_present = nullptr;
        PresentCallback g_on_present_always = nullptr;

        NvnDeviceGetProcAddressFn    g_orig_get_proc           = nullptr;
        NvnQueuePresentTextureFn     g_orig_present            = nullptr;
        NvnCommandBufferInitializeFn g_orig_cmd_buf_initialize = nullptr;
        NVNdevice                   *g_device                  = nullptr;
        NVNqueue                    *g_queue                   = nullptr;
        NVNcommandBuffer            *g_cmd_buf                 = nullptr;

        constexpr int                                           kMaxSwapchainTextures = 8;
        std::array<const nvn::Texture *, kMaxSwapchainTextures> g_swapchain_textures {};
        int                                                     g_swapchain_texture_count = 0;

        NvnWindowBuilderSetTexturesFn g_orig_window_builder_set_textures = nullptr;
        NvnWindowSetCropFn            g_orig_window_set_crop             = nullptr;
        NvnWindowAcquireTextureFn     g_orig_window_acquire              = nullptr;
        AcquireCallback               g_on_acquire                       = nullptr;
        NvnTextureInitializeFn        g_orig_texture_init                = nullptr;
        TextureInitCallback           g_on_texture_init                  = nullptr;
        RegisterTextureFn             g_orig_reg_tex                     = nullptr;
        SetTexturePoolFn              g_orig_set_pool                    = nullptr;
        BindTextureFn                 g_orig_bind_tex                    = nullptr;
        NVNtexturePool               *g_cur_pool                        = nullptr;
        RegTexCallback                g_on_reg_tex                       = nullptr;
        SetPoolCallback               g_on_set_pool                      = nullptr;
        BindTexCallback               g_on_bind_tex                      = nullptr;

        int g_crop_w = 0;
        int g_crop_h = 0;

        bool g_hooks_installed  = false;
        bool g_cpp_procs_loaded = false;

        void WindowBuilderSetTexturesHook(NVNwindowBuilder *builder, int num_textures, NVNtexture *const *textures) {
            if (textures != nullptr && num_textures > 0) {
                g_swapchain_texture_count = std::min(num_textures, kMaxSwapchainTextures);
                for (int i = 0; i < g_swapchain_texture_count; ++i) {
                    g_swapchain_textures[i] = reinterpret_cast<const nvn::Texture *>(textures[i]);
                }
            }

            if (g_orig_window_builder_set_textures != nullptr) {
                g_orig_window_builder_set_textures(builder, num_textures, textures);
            }
        }

        NVNwindowAcquireTextureResult WindowAcquireTextureHook(NVNwindow *window, NVNsync *sync, int *texture_index) {
            if (g_orig_window_acquire == nullptr) {
                return NVN_WINDOW_ACQUIRE_TEXTURE_RESULT_SUCCESS;
            }
            NVNwindowAcquireTextureResult r = g_orig_window_acquire(window, sync, texture_index);

            if (g_on_acquire != nullptr && texture_index != nullptr) {
                const int idx = *texture_index;
                const nvn::Texture *tex =
                    (idx >= 0 && idx < g_swapchain_texture_count) ? g_swapchain_textures[idx] : nullptr;
                g_on_acquire(window, idx, tex);
            }
            return r;
        }

        static NVNboolean TextureInitWrapper(NVNtexture *texture, const NVNtextureBuilder *builder) {
            NVNboolean r = (g_orig_texture_init != nullptr) ? g_orig_texture_init(texture, builder) : 0;
            if (g_on_texture_init != nullptr && texture != nullptr) {
                g_on_texture_init(texture);
            }
            return r;
        }

        void RegisterTexWrapper(const NVNtexturePool *pool, int index, const NVNtexture *tex,
                                const NVNtextureView *view) {
            if (g_on_reg_tex != nullptr) g_on_reg_tex(const_cast<NVNtexturePool *>(pool), index, tex);
            if (g_orig_reg_tex != nullptr) g_orig_reg_tex(pool, index, tex, view);
        }

        void SetTexPoolWrapper(NVNcommandBuffer *cmd, const NVNtexturePool *pool) {
            g_cur_pool = const_cast<NVNtexturePool *>(pool);
            if (g_on_set_pool != nullptr) g_on_set_pool(g_cur_pool);
            if (g_orig_set_pool != nullptr) g_orig_set_pool(cmd, pool);
        }

        void BindTexWrapper(NVNcommandBuffer *cmd, NVNshaderStage stage, int index,
                            NVNtextureHandle handle) {
            if (g_on_bind_tex != nullptr) g_on_bind_tex(g_cur_pool, (unsigned long long)handle);
            if (g_orig_bind_tex != nullptr) g_orig_bind_tex(cmd, stage, index, handle);
        }

        void WindowSetCropHook(NVNwindow *window, int x, int y, int w, int h) {
            g_crop_w = w;
            g_crop_h = h;

            if (g_orig_window_set_crop != nullptr) {
                g_orig_window_set_crop(window, x, y, w, h);
            }
        }

        static auto CmdBufInitializeWrapper(NVNcommandBuffer *buffer, NVNdevice *device) -> NVNboolean {
            if (g_cmd_buf == nullptr && buffer != nullptr) {
                g_cmd_buf = buffer;
            }

            if (g_orig_cmd_buf_initialize == nullptr) {
                return 0;
            }

            return g_orig_cmd_buf_initialize(buffer, device);
        }

        static void QueuePresentTextureWrapper(NVNqueue *queue, NVNwindow *window, int texture_index) {
            if (g_queue == nullptr && queue != nullptr) {
                g_queue = queue;
            }

            // Always-on hooks first: a capture scheduled here must see the game
            // frame without the ImGui overlay drawn on top of it.
            if (g_on_present_always != nullptr) {
                g_on_present_always(queue, window, texture_index);
            }

            if (Config::enableImGUI && g_on_present != nullptr) {
                g_on_present(queue, window, texture_index);
            }

            if (g_orig_present != nullptr) {
                g_orig_present(queue, window, texture_index);
            }
        }

        HOOK_DEFINE_TRAMPOLINE(DeviceGetProcAddressHook) {
            static auto Callback(const NVNdevice *device, const char *name) -> PFNNVNGENERICFUNCPTRPROC {
                if (g_device == nullptr && device != nullptr) {
                    g_device = const_cast<NVNdevice *>(device);
                }

                PFNNVNGENERICFUNCPTRPROC fn = Orig(device, name);
                if (fn == nullptr || name == nullptr) {
                    return fn;
                }

                if (std::strcmp(name, "nvnDeviceGetProcAddress") == 0) {
                    g_orig_get_proc = reinterpret_cast<NvnDeviceGetProcAddressFn>(fn);
                }

                if (std::strcmp(name, "nvnCommandBufferInitialize") == 0) {
                    g_orig_cmd_buf_initialize = reinterpret_cast<NvnCommandBufferInitializeFn>(fn);
                    return reinterpret_cast<PFNNVNGENERICFUNCPTRPROC>(&CmdBufInitializeWrapper);
                }

                if (std::strcmp(name, "nvnWindowBuilderSetTextures") == 0) {
                    g_orig_window_builder_set_textures = reinterpret_cast<NvnWindowBuilderSetTexturesFn>(fn);
                    return reinterpret_cast<PFNNVNGENERICFUNCPTRPROC>(&WindowBuilderSetTexturesHook);
                }

                if (std::strcmp(name, "nvnWindowSetCrop") == 0) {
                    g_orig_window_set_crop = reinterpret_cast<NvnWindowSetCropFn>(fn);
                    return reinterpret_cast<PFNNVNGENERICFUNCPTRPROC>(&WindowSetCropHook);
                }

                if (std::strcmp(name, "nvnWindowAcquireTexture") == 0) {
                    g_orig_window_acquire = reinterpret_cast<NvnWindowAcquireTextureFn>(fn);
                    return reinterpret_cast<PFNNVNGENERICFUNCPTRPROC>(&WindowAcquireTextureHook);
                }

                if (std::strcmp(name, "nvnTextureInitialize") == 0) {
                    g_orig_texture_init = reinterpret_cast<NvnTextureInitializeFn>(fn);
                    return reinterpret_cast<PFNNVNGENERICFUNCPTRPROC>(&TextureInitWrapper);
                }

                if (std::strcmp(name, "nvnTexturePoolRegisterTexture") == 0) {
                    g_orig_reg_tex = reinterpret_cast<RegisterTextureFn>(fn);
                    return reinterpret_cast<PFNNVNGENERICFUNCPTRPROC>(&RegisterTexWrapper);
                }

                if (std::strcmp(name, "nvnCommandBufferSetTexturePool") == 0) {
                    g_orig_set_pool = reinterpret_cast<SetTexturePoolFn>(fn);
                    return reinterpret_cast<PFNNVNGENERICFUNCPTRPROC>(&SetTexPoolWrapper);
                }

                if (std::strcmp(name, "nvnCommandBufferBindTexture") == 0) {
                    g_orig_bind_tex = reinterpret_cast<BindTextureFn>(fn);
                    return reinterpret_cast<PFNNVNGENERICFUNCPTRPROC>(&BindTexWrapper);
                }

                if (std::strcmp(name, "nvnQueuePresentTexture") == 0) {
                    g_orig_present = reinterpret_cast<NvnQueuePresentTextureFn>(fn);
                    return reinterpret_cast<PFNNVNGENERICFUNCPTRPROC>(&QueuePresentTextureWrapper);
                }

                return fn;
            }
        };

        PFNNVNGENERICFUNCPTRPROC RawGetProcAddress(const NVNdevice *device, const char *name) {
            if (g_hooks_installed) {
                return DeviceGetProcAddressHook::Orig(device, name);
            }
            return (g_orig_get_proc != nullptr) ? g_orig_get_proc(device, name) : nullptr;
        }

    }

    auto InstallHooks(PresentCallback on_present) -> bool {
        if (g_hooks_installed) {
            if (g_on_present == nullptr) {
                g_on_present = on_present;
            }
            return true;
        }

        g_on_present = on_present;

        const auto get_proc = nvnBootstrapLoader("nvnDeviceGetProcAddress");
        if (get_proc == nullptr) {
            return false;
        }

        g_orig_get_proc = reinterpret_cast<NvnDeviceGetProcAddressFn>(get_proc);
        DeviceGetProcAddressHook::InstallAtPtr(reinterpret_cast<uintptr_t>(get_proc));
        g_hooks_installed = true;
        return true;
    }

    auto InstallAlwaysPresent(PresentCallback on_present) -> void {
        g_on_present_always = on_present;
    }

    auto InstallAcquireCallback(AcquireCallback cb) -> void {
        g_on_acquire = cb;
    }

    auto InstallTextureInitCallback(TextureInitCallback cb) -> void {
        g_on_texture_init = cb;
    }

    auto InstallTextureTrace(RegTexCallback reg, SetPoolCallback setpool, BindTexCallback bind) -> void {
        g_on_reg_tex = reg;
        g_on_set_pool = setpool;
        g_on_bind_tex = bind;
    }

    auto LoadCppProcsOnce() -> void {
        if (g_cpp_procs_loaded) {
            return;
        }
        if (g_device == nullptr || (!g_hooks_installed && g_orig_get_proc == nullptr)) {
            return;
        }
        nvnLoadCPPProcs(
            reinterpret_cast<nvn::Device *>(g_device),
            reinterpret_cast<nvn::DeviceGetProcAddressFunc>(&RawGetProcAddress)
        );
        g_cpp_procs_loaded = true;
    }

    auto GetDevice() -> NVNdevice * { return g_device; }
    auto GetQueue() -> NVNqueue * { return g_queue; }
    auto GetCommandBuffer() -> NVNcommandBuffer * { return g_cmd_buf; }
    auto GetDeviceGetProcAddress() -> PFNNVNDEVICEGETPROCADDRESSPROC {
        return g_hooks_installed ? &RawGetProcAddress : g_orig_get_proc;
    }

    auto GetCropWidth() -> int { return g_crop_w; }
    auto GetCropHeight() -> int { return g_crop_h; }

    auto GetSwapchainTextureCount() -> int { return g_swapchain_texture_count; }

    auto GetSwapchainTextureForBackend(int index) -> const nvn::Texture * {
        if (index < 0 || index >= g_swapchain_texture_count) {
            return nullptr;
        }
        return g_swapchain_textures[static_cast<size_t>(index)];
    }

    auto GetSwapchainTextureSize(int index, int *out_w, int *out_h) -> bool {
        if (out_w != nullptr) *out_w = 0;
        if (out_h != nullptr) *out_h = 0;

        const nvn::Texture *tex = GetSwapchainTextureForBackend(index);
        if (tex == nullptr) return false;

        if (out_w != nullptr) *out_w = tex->GetWidth();
        if (out_h != nullptr) *out_h = tex->GetHeight();
        return true;
    }

}
