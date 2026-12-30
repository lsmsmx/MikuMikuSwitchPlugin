#include "MemoryHooks.hpp"
#include "lib.hpp"
#include "logger.hpp"
#include "Config.hpp"
#include <atomic>
#include <cstdint>
#include <cstddef>
#include <cstring>
#include <vector>
#include <algorithm>


namespace MemoryHooks {

    using AllocFn            = void*     (*)(void* allocator, size_t size);
    using AllocAlignFn       = void*     (*)(void* allocator, size_t size, size_t align);
    using GetSizeOfFn        = size_t    (*)(void* allocator, const void* ptr);
    using SetAllocModeFn     = void      (*)(void* allocator, int mode);
    using SegaFreeFn         = void      (*)(void* ptr);

    using NvnProcFn          = void      (*)();
    using NvnGetProcFn       = NvnProcFn (*)(void* device, const char* name);
    using NvnMemPoolInitFn   = int       (*)(void* pool, const void* builder);
    using NvnMemPoolFinFn    = void      (*)(void* pool);
    using NvnMemPoolBufAddrFn= uint64_t  (*)(const void* pool);
    using NvnMemPoolSizeFn   = size_t    (*)(const void* pool);
    using NvnMemPoolFlagsFn  = int       (*)(const void* pool);
    using NvnMemPoolMapFn    = void*     (*)(const void* pool);
    using NvnMemPoolRangeFn  = void      (*)(const void* pool, ptrdiff_t offset, size_t size);
    using NvnMemPoolLabelFn  = void      (*)(void* pool, const char* label);
    using NvnBufSetStorFn    = void      (*)(void* bb, const void* pool, ptrdiff_t offset, size_t size);
    using NvnTexSetStorFn    = void      (*)(void* tb, const void* pool, ptrdiff_t offset);
    using NvnCmdAddMemFn     = void      (*)(void* cmd, const void* pool, ptrdiff_t offset, size_t size);

    static AllocFn             s_StdAllocFn               = nullptr;
    static AllocAlignFn        s_StdAllocAlignFn          = nullptr;
    static GetSizeOfFn         s_StdGetSizeOfFn           = nullptr;
    static SetAllocModeFn      s_SetGpuAllocModeFn        = nullptr;
    static SegaFreeFn          s_SegaFreeFn               = nullptr;

    static NvnGetProcFn        s_OrigNvnGetProc           = nullptr;
    static NvnMemPoolInitFn    s_OrigNvnMemPoolInit       = nullptr;
    static NvnMemPoolFinFn     s_OrigNvnMemPoolFin        = nullptr;
    static NvnMemPoolBufAddrFn s_OrigNvnMemPoolGetBufAddr = nullptr;
    static NvnMemPoolSizeFn    s_OrigNvnMemPoolGetSize    = nullptr;
    static NvnMemPoolFlagsFn   s_OrigNvnMemPoolGetFlags   = nullptr;
    static NvnMemPoolMapFn     s_OrigNvnMemPoolMap        = nullptr;
    static NvnMemPoolRangeFn   s_OrigNvnMemPoolFlush      = nullptr;
    static NvnMemPoolRangeFn   s_OrigNvnMemPoolInval      = nullptr;
    static NvnMemPoolLabelFn   s_OrigNvnMemPoolSetLabel   = nullptr;
    static NvnBufSetStorFn     s_OrigNvnBufSetStor        = nullptr;
    static NvnTexSetStorFn     s_OrigNvnTexSetStor        = nullptr;
    static NvnCmdAddMemFn      s_OrigNvnCmdAddMem         = nullptr;

    // =========================================================================
    // PATCHED 128 MB (+0xb2b8c110) -> 32 MB AT FUN_00214c70 (0x214ca0 & 0x214ccc):
    //   +96 MB returned to 900 MB LARGE heap!
    //   4 MB  (CPU / align < 0x1000)                  [measured peak: 0.34 MB]
    //   20 MB (OOB page pool, NO inline headers)      [measured peak: 12.51 MB]
    //   8 MB  (SINGLE master SHADER_CODE NVN pool)    [measured peak: 3.31 MB]
    // =========================================================================
    static constexpr uintptr_t OFF_MAIN_128M_ALLOCATOR = 0xb2b8c110;
    static constexpr uintptr_t OFF_PATCH_MEMALIGN_32M  = 0x00214ca0; // mov w0, #0x08000000 -> #0x02000000
    static constexpr uintptr_t OFF_PATCH_STDINIT_32M   = 0x00214ccc; // mov w2, #0x08000000 -> #0x02000000
    static constexpr uint32_t  INST_MOV_W0_32M         = 0x320703e0;
    static constexpr uint32_t  INST_MOV_W2_32M         = 0x320703e2;

    static constexpr size_t    MAIN_32M_TOTAL_SIZE     = 0x02000000; // 32 MB
    static constexpr size_t    MAIN_4M_CPU_SIZE        = 0x00400000; // 4 MB
    static constexpr size_t    MAIN_28M_GPU_SIZE       = 0x01C00000; // 28 MB (20 OOB + 8 SHADER)
    static constexpr size_t    OOB_POOL_SIZE           = 0x01400000; // 20 MB
    static constexpr size_t    SHADER_ARENA_SIZE       = 0x00800000; // 8 MB
    static constexpr size_t    GPU_PAGE_SIZE           = 0x1000;
    static constexpr size_t    OOB_NUM_PAGES           = OOB_POOL_SIZE / GPU_PAGE_SIZE;     // 5120
    static constexpr size_t    SHADER_NUM_PAGES        = SHADER_ARENA_SIZE / GPU_PAGE_SIZE; // 2048
    static constexpr size_t    SHADER_MAP_MAX_ENTRIES  = 4096;

    static constexpr uint32_t  NVN_FLAG_CPU_NO_ACCESS  = 0x01u;
    static constexpr uint32_t  NVN_FLAG_CPU_CACHED     = 0x04u;
    static constexpr uint32_t  NVN_FLAG_GPU_CACHED     = 0x20u;
    static constexpr uint32_t  NVN_FLAG_SHADER_CODE    = 0x40u;

    // --- 20 MB OOB page pool (metadata in BSS) ---
    static std::atomic_flag      s_GpuLock = ATOMIC_FLAG_INIT;
    static uint64_t              s_GpuUsedBits[OOB_NUM_PAGES / 64]{};
    static uint16_t              s_GpuSpanPages[OOB_NUM_PAGES]{};

    static void*                 s_Main128Alloc  = nullptr;
    static uintptr_t             s_GpuSubStart   = 0;
    static uintptr_t             s_GpuSubEnd     = 0;
    static size_t                s_GpuTotalPages = 0;
    static std::atomic<bool>     s_GpuSubReady{false};

    // --- 8 MB SINGLE MASTER SHADER_CODE NVNmemoryPool ---
    struct ShaderPoolEntry {
        const void* pool;
        size_t      offset;
        size_t      size;
        uint16_t    startPage;
        uint16_t    nPages;
        uint32_t    flags;
    };

    alignas(64) static uint8_t   s_MasterShaderPoolBuf[0x200]{};
    static std::atomic_flag      s_MasterInitLock = ATOMIC_FLAG_INIT;
    static std::atomic<bool>     s_MasterPoolReady{false};
    static std::atomic<bool>     s_MasterPoolFailed{false};
    static std::atomic<uint64_t> s_MasterShaderGpuAddr{0};

    static std::atomic_flag      s_ShaderLock = ATOMIC_FLAG_INIT;
    static uint64_t              s_ShaderUsedBits[SHADER_NUM_PAGES / 64]{};
    static ShaderPoolEntry       s_ShaderMap[SHADER_MAP_MAX_ENTRIES]{};
    static size_t                s_ShaderHighWater = 0;

    static uintptr_t             s_ShaderArenaStart      = 0;
    static size_t                s_ShaderArenaTotalPages = 0;
    static std::atomic<bool>     s_ShaderArenaReady{false};
    static std::atomic<uint32_t> s_ShaderPackedCount{0};

    static inline void SpinLock(std::atomic_flag& f) {
        while (f.test_and_set(std::memory_order_acquire)) {}
    }

    static inline void SpinUnlock(std::atomic_flag& f) {
        f.clear(std::memory_order_release);
    }

    static inline bool BitIsUsed(const uint64_t* bits, size_t idx) {
        return (bits[idx >> 6] & (1ull << (idx & 63))) != 0;
    }

    static inline void BitSetUsed(uint64_t* bits, size_t idx, bool used) {
        uint64_t mask = 1ull << (idx & 63);
        if (used) bits[idx >> 6] |= mask;
        else      bits[idx >> 6] &= ~mask;
    }

    static inline bool BitSpanFree(const uint64_t* bits, size_t start, size_t count) {
        for (size_t i = 0; i < count; i++) {
            if (BitIsUsed(bits, start + i)) return false;
        }
        return true;
    }

    static inline void BitMarkSpan(uint64_t* bits, size_t start, size_t count, bool used) {
        for (size_t i = 0; i < count; i++) BitSetUsed(bits, start + i, used);
    }

    static void FlushDataCache(const void* addr, size_t size) {
        uint64_t ctr = 0;
        __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
        size_t lineSize = 4ull << ((ctr >> 16) & 0xf);
        if (lineSize < 16) lineSize = 64;

        uintptr_t start = reinterpret_cast<uintptr_t>(addr) & ~(lineSize - 1);
        uintptr_t end   = (reinterpret_cast<uintptr_t>(addr) + size + lineSize - 1) & ~(lineSize - 1);
        for (uintptr_t p = start; p < end; p += lineSize) {
            __asm__ volatile("dc cvac, %0" :: "r"(p) : "memory");
        }
        __asm__ volatile("dsb sy" ::: "memory");
    }

    // =========================================================================
    // 20 MB OOB POOL + 8 MB MASTER SHADER_CODE ARENA
    // =========================================================================
    static inline bool InGpuSubPool(const void* ptr) {
        if (!s_GpuSubReady.load(std::memory_order_acquire) || ptr == nullptr) return false;
        uintptr_t p = reinterpret_cast<uintptr_t>(ptr);
        return p >= s_GpuSubStart && p < s_GpuSubEnd;
    }

    static void GpuSubInit(void* gpuAddr, size_t totalSize) {
        uintptr_t rawStart     = reinterpret_cast<uintptr_t>(gpuAddr);
        uintptr_t rawEnd       = rawStart + totalSize;
        uintptr_t alignedStart = (rawStart + GPU_PAGE_SIZE - 1) & ~(GPU_PAGE_SIZE - 1);
        uintptr_t alignedEnd   = rawEnd & ~(GPU_PAGE_SIZE - 1);
        size_t totalPages      = (alignedEnd > alignedStart)
            ? (alignedEnd - alignedStart) / GPU_PAGE_SIZE
            : 0;

        size_t oobPages    = std::min<size_t>(totalPages, OOB_NUM_PAGES);
        size_t remPages    = (totalPages > oobPages) ? (totalPages - oobPages) : 0;
        size_t shaderPages = std::min<size_t>(remPages, SHADER_NUM_PAGES);

        SpinLock(s_GpuLock);
        std::memset(s_GpuUsedBits, 0, sizeof(s_GpuUsedBits));
        std::memset(s_GpuSpanPages, 0, sizeof(s_GpuSpanPages));
        s_GpuSubStart   = alignedStart;
        s_GpuTotalPages = oobPages;
        s_GpuSubEnd     = s_GpuSubStart + oobPages * GPU_PAGE_SIZE;
        SpinUnlock(s_GpuLock);

        SpinLock(s_ShaderLock);
        std::memset(s_ShaderUsedBits, 0, sizeof(s_ShaderUsedBits));
        std::memset(s_ShaderMap, 0, sizeof(s_ShaderMap));
        s_ShaderHighWater       = 0;
        s_ShaderArenaStart      = s_GpuSubEnd;
        s_ShaderArenaTotalPages = shaderPages;
        s_ShaderPackedCount.store(0, std::memory_order_release);
        SpinUnlock(s_ShaderLock);

        s_MasterPoolReady.store(false, std::memory_order_release);
        s_MasterPoolFailed.store(false, std::memory_order_release);
        s_MasterShaderGpuAddr.store(0, std::memory_order_release);

        s_GpuSubReady.store(true, std::memory_order_release);
        s_ShaderArenaReady.store(shaderPages > 0, std::memory_order_release);
    }

    static void GpuSubReset() {
        s_ShaderArenaReady.store(false, std::memory_order_release);
        s_GpuSubReady.store(false, std::memory_order_release);

        SpinLock(s_MasterInitLock);
        if (s_MasterPoolReady.exchange(false, std::memory_order_acq_rel) && s_OrigNvnMemPoolFin) {
            s_OrigNvnMemPoolFin(s_MasterShaderPoolBuf);
        }
        s_MasterShaderGpuAddr.store(0, std::memory_order_release);
        s_MasterPoolFailed.store(false, std::memory_order_release);
        SpinUnlock(s_MasterInitLock);

        SpinLock(s_ShaderLock);
        std::memset(s_ShaderUsedBits, 0, sizeof(s_ShaderUsedBits));
        std::memset(s_ShaderMap, 0, sizeof(s_ShaderMap));
        s_ShaderHighWater       = 0;
        s_ShaderArenaStart      = 0;
        s_ShaderArenaTotalPages = 0;
        s_ShaderPackedCount.store(0, std::memory_order_release);
        SpinUnlock(s_ShaderLock);

        SpinLock(s_GpuLock);
        std::memset(s_GpuUsedBits, 0, sizeof(s_GpuUsedBits));
        std::memset(s_GpuSpanPages, 0, sizeof(s_GpuSpanPages));
        s_GpuSubStart   = 0;
        s_GpuSubEnd     = 0;
        s_GpuTotalPages = 0;
        SpinUnlock(s_GpuLock);
    }

    static void* GpuSubAlloc(size_t size, size_t align) {
        if (size == 0 || size > OOB_POOL_SIZE) return nullptr;
        if (align < GPU_PAGE_SIZE) align = GPU_PAGE_SIZE;
        if ((align & (align - 1)) != 0) return nullptr;

        size_t nPages = (size + GPU_PAGE_SIZE - 1) / GPU_PAGE_SIZE;

        SpinLock(s_GpuLock);
        if (nPages == 0 || nPages > s_GpuTotalPages) {
            SpinUnlock(s_GpuLock);
            return nullptr;
        }

        size_t found = s_GpuTotalPages;
        if (align <= GPU_PAGE_SIZE) {
            for (size_t p = 0; p + nPages <= s_GpuTotalPages; ) {
                if (BitIsUsed(s_GpuUsedBits, p)) {
                    uint16_t skip = s_GpuSpanPages[p];
                    p += (skip > 0) ? skip : 1;
                    continue;
                }
                if (BitSpanFree(s_GpuUsedBits, p, nPages)) {
                    found = p;
                    break;
                }
                p++;
            }
        } else {
            size_t alignMask = align - 1;
            size_t p = s_GpuTotalPages - nPages;
            while (true) {
                uintptr_t addr = s_GpuSubStart + p * GPU_PAGE_SIZE;
                if ((addr & alignMask) == 0 && BitSpanFree(s_GpuUsedBits, p, nPages)) {
                    found = p;
                    break;
                }
                if (p == 0) break;
                p--;
            }
        }

        void* result = nullptr;
        if (found < s_GpuTotalPages) {
            BitMarkSpan(s_GpuUsedBits, found, nPages, true);
            s_GpuSpanPages[found] = static_cast<uint16_t>(nPages);
            result = reinterpret_cast<void*>(s_GpuSubStart + found * GPU_PAGE_SIZE);
        }
        SpinUnlock(s_GpuLock);
        return result;
    }

    static void GpuSubFree(void* ptr) {
        if (!ptr) return;
        uintptr_t p = reinterpret_cast<uintptr_t>(ptr);

        SpinLock(s_GpuLock);
        if (p >= s_GpuSubStart && p < s_GpuSubEnd) {
            size_t off = p - s_GpuSubStart;
            if ((off & (GPU_PAGE_SIZE - 1)) == 0) {
                size_t idx = off / GPU_PAGE_SIZE;
                if (idx < s_GpuTotalPages && s_GpuSpanPages[idx] > 0) {
                    size_t nPages = s_GpuSpanPages[idx];
                    s_GpuSpanPages[idx] = 0;
                    BitMarkSpan(s_GpuUsedBits, idx, nPages, false);
                }
            }
        }
        SpinUnlock(s_GpuLock);
    }

    static size_t GpuSubGetSize(const void* ptr) {
        if (!ptr) return 0;
        uintptr_t p = reinterpret_cast<uintptr_t>(ptr);

        size_t res = 0;
        SpinLock(s_GpuLock);
        if (p >= s_GpuSubStart && p < s_GpuSubEnd) {
            size_t off = p - s_GpuSubStart;
            if ((off & (GPU_PAGE_SIZE - 1)) == 0) {
                size_t idx = off / GPU_PAGE_SIZE;
                if (idx < s_GpuTotalPages) {
                    res = static_cast<size_t>(s_GpuSpanPages[idx]) * GPU_PAGE_SIZE;
                }
            }
        }
        SpinUnlock(s_GpuLock);
        return res;
    }

    static void* GpuSubTryReallocInPlace(void* ptr, size_t newSize, size_t& outOldSize) {
        outOldSize = 0;
        uintptr_t p = reinterpret_cast<uintptr_t>(ptr);

        SpinLock(s_GpuLock);
        if (p < s_GpuSubStart || p >= s_GpuSubEnd) {
            SpinUnlock(s_GpuLock);
            return nullptr;
        }
        size_t off = p - s_GpuSubStart;
        if ((off & (GPU_PAGE_SIZE - 1)) != 0) {
            SpinUnlock(s_GpuLock);
            return nullptr;
        }
        size_t idx = off / GPU_PAGE_SIZE;
        if (idx >= s_GpuTotalPages || s_GpuSpanPages[idx] == 0) {
            SpinUnlock(s_GpuLock);
            return nullptr;
        }

        size_t oldPages = s_GpuSpanPages[idx];
        outOldSize = oldPages * GPU_PAGE_SIZE;

        if (newSize == 0) {
            s_GpuSpanPages[idx] = 0;
            BitMarkSpan(s_GpuUsedBits, idx, oldPages, false);
            SpinUnlock(s_GpuLock);
            return nullptr;
        }

        size_t newPages = (newSize + GPU_PAGE_SIZE - 1) / GPU_PAGE_SIZE;
        if (newPages <= oldPages) {
            if (newPages < oldPages) {
                BitMarkSpan(s_GpuUsedBits, idx + newPages, oldPages - newPages, false);
                s_GpuSpanPages[idx] = static_cast<uint16_t>(newPages);
            }
            SpinUnlock(s_GpuLock);
            return ptr;
        }

        size_t extra = newPages - oldPages;
        if (idx + newPages <= s_GpuTotalPages && BitSpanFree(s_GpuUsedBits, idx + oldPages, extra)) {
            BitMarkSpan(s_GpuUsedBits, idx + oldPages, extra, true);
            s_GpuSpanPages[idx] = static_cast<uint16_t>(newPages);
            SpinUnlock(s_GpuLock);
            return ptr;
        }

        SpinUnlock(s_GpuLock);
        return nullptr;
    }

    static bool EnsureMasterShaderPool(uint64_t devicePtr) {
        if (s_MasterPoolReady.load(std::memory_order_acquire)) return true;
        if (s_MasterPoolFailed.load(std::memory_order_acquire)) return false;
        if (!s_ShaderArenaReady.load(std::memory_order_acquire) || !s_OrigNvnMemPoolInit) return false;

        SpinLock(s_MasterInitLock);
        if (s_MasterPoolReady.load(std::memory_order_relaxed)) {
            SpinUnlock(s_MasterInitLock);
            return true;
        }
        if (s_MasterPoolFailed.load(std::memory_order_relaxed)) {
            SpinUnlock(s_MasterInitLock);
            return false;
        }

        size_t arenaBytes = s_ShaderArenaTotalPages * GPU_PAGE_SIZE;
        std::memset(s_MasterShaderPoolBuf, 0, sizeof(s_MasterShaderPoolBuf));

        uint64_t mb[8]{};
        mb[1] = devicePtr;
        mb[2] = static_cast<uint64_t>(s_ShaderArenaStart);
        mb[3] = static_cast<uint64_t>(arenaBytes);
        mb[4] = NVN_FLAG_CPU_CACHED | NVN_FLAG_GPU_CACHED | NVN_FLAG_SHADER_CODE; // 0x64

        int ok = s_OrigNvnMemPoolInit(s_MasterShaderPoolBuf, mb);
        if (ok) {
            if (s_OrigNvnMemPoolGetBufAddr) {
                uint64_t addr = s_OrigNvnMemPoolGetBufAddr(s_MasterShaderPoolBuf);
                s_MasterShaderGpuAddr.store(addr, std::memory_order_release);
            }
            s_MasterPoolReady.store(true, std::memory_order_release);
        } else {
            s_MasterPoolFailed.store(true, std::memory_order_release);
        }
        SpinUnlock(s_MasterInitLock);
        return ok != 0;
    }

    static bool ShaderArenaAlloc(const void* pool, size_t size, uint32_t origFlags,
                                 void*& outDst, size_t& outOffset) {
        outDst = nullptr;
        outOffset = 0;

        if (!s_ShaderArenaReady.load(std::memory_order_acquire)) return false;
        if (pool == nullptr || size == 0 || (size & (GPU_PAGE_SIZE - 1)) != 0 || size > SHADER_ARENA_SIZE) {
            return false;
        }

        size_t nPages = size / GPU_PAGE_SIZE;

        SpinLock(s_ShaderLock);
        if (nPages == 0 || nPages > s_ShaderArenaTotalPages) {
            SpinUnlock(s_ShaderLock);
            return false;
        }

        size_t slot = SHADER_MAP_MAX_ENTRIES;
        for (size_t i = 0; i < SHADER_MAP_MAX_ENTRIES; i++) {
            if (s_ShaderMap[i].pool == nullptr) {
                slot = i;
                break;
            }
        }
        if (slot == SHADER_MAP_MAX_ENTRIES) {
            SpinUnlock(s_ShaderLock);
            return false;
        }

        size_t found = s_ShaderArenaTotalPages;
        for (size_t p = 0; p + nPages <= s_ShaderArenaTotalPages; p++) {
            if (BitSpanFree(s_ShaderUsedBits, p, nPages)) {
                found = p;
                break;
            }
        }

        bool ok = false;
        if (found < s_ShaderArenaTotalPages) {
            BitMarkSpan(s_ShaderUsedBits, found, nPages, true);
            size_t off = found * GPU_PAGE_SIZE;
            s_ShaderMap[slot].pool      = pool;
            s_ShaderMap[slot].offset    = off;
            s_ShaderMap[slot].size      = size;
            s_ShaderMap[slot].startPage = static_cast<uint16_t>(found);
            s_ShaderMap[slot].nPages    = static_cast<uint16_t>(nPages);
            s_ShaderMap[slot].flags     = origFlags;
            if (slot + 1 > s_ShaderHighWater) s_ShaderHighWater = slot + 1;
            s_ShaderPackedCount.fetch_add(1, std::memory_order_release);
            outDst = reinterpret_cast<void*>(s_ShaderArenaStart + off);
            outOffset = off;
            ok = true;
        }
        SpinUnlock(s_ShaderLock);
        return ok;
    }

    static bool ShaderArenaFind(const void* pool, ShaderPoolEntry& out) {
        if (pool == nullptr || s_ShaderPackedCount.load(std::memory_order_acquire) == 0) {
            return false;
        }
        bool found = false;
        SpinLock(s_ShaderLock);
        size_t limit = s_ShaderHighWater;
        for (size_t i = 0; i < limit; i++) {
            if (s_ShaderMap[i].pool == pool) {
                out = s_ShaderMap[i];
                found = true;
                break;
            }
        }
        SpinUnlock(s_ShaderLock);
        return found;
    }

    static bool ShaderArenaFreeByPool(const void* pool) {
        if (pool == nullptr || s_ShaderPackedCount.load(std::memory_order_acquire) == 0) {
            return false;
        }
        bool found = false;
        SpinLock(s_ShaderLock);
        size_t limit = s_ShaderHighWater;
        for (size_t i = 0; i < limit; i++) {
            if (s_ShaderMap[i].pool == pool) {
                size_t start = s_ShaderMap[i].startPage;
                size_t count = s_ShaderMap[i].nPages;
                s_ShaderMap[i] = {};
                if (start + count <= s_ShaderArenaTotalPages) {
                    BitMarkSpan(s_ShaderUsedBits, start, count, false);
                }
                s_ShaderPackedCount.fetch_sub(1, std::memory_order_release);
                found = true;
                break;
            }
        }
        while (s_ShaderHighWater > 0 && s_ShaderMap[s_ShaderHighWater - 1].pool == nullptr) {
            s_ShaderHighWater--;
        }
        SpinUnlock(s_ShaderLock);
        return found;
    }

    inline uintptr_t ResolveSymbol(const char* sym) {
        for (int i = static_cast<int>(exl::util::ModuleIndex::Start);
             i < static_cast<int>(exl::util::ModuleIndex::End); i++) {
            auto index = static_cast<exl::util::ModuleIndex>(i);
            if (exl::util::HasModule(index)) {
                Elf_Sym* symbol = exl::reloc::GetSymbol(index, sym);
                if (symbol != nullptr) {
                    return exl::util::GetModuleInfo(index).m_Total.m_Start + symbol->st_value;
                }
            }
        }
        return 0;
    }

    inline void EnsureSdkAllocators() {
        if (!s_StdAllocFn) {
            s_StdAllocFn = reinterpret_cast<AllocFn>(
                ResolveSymbol("_ZN2nn3mem17StandardAllocator8AllocateEm")
            );
        }
        if (!s_StdAllocAlignFn) {
            s_StdAllocAlignFn = reinterpret_cast<AllocAlignFn>(
                ResolveSymbol("_ZN2nn3mem17StandardAllocator8AllocateEmm")
            );
        }
        if (!s_StdGetSizeOfFn) {
            s_StdGetSizeOfFn = reinterpret_cast<GetSizeOfFn>(
                ResolveSymbol("_ZNK2nn3mem17StandardAllocator9GetSizeOfEPKv")
            );
        }
        if (!s_SegaFreeFn) {
            uintptr_t base = exl::util::GetMainModuleInfo().m_Total.m_Start;
            s_SegaFreeFn = reinterpret_cast<SegaFreeFn>(base + 0x0004bdf0);
        }
    }

    // =========================================================================
    // FAST CALLER + PARENT CALLER TRACER (ARM64 FP WALK)
    // =========================================================================
    struct FrameRecord {
        FrameRecord* next;
        uintptr_t lr;
    };

    inline void GetCallers(uintptr_t& caller, uintptr_t& parentCaller) {
        uintptr_t base = exl::util::GetMainModuleInfo().m_Total.m_Start;
        caller = 0;
        parentCaller = 0;

        auto* fp = reinterpret_cast<FrameRecord*>(__builtin_frame_address(0));
        if (fp && ((reinterpret_cast<uintptr_t>(fp) & 7) == 0)) {
            if (fp->lr >= base) caller = fp->lr - base;
            if (fp->next && ((reinterpret_cast<uintptr_t>(fp->next) & 7) == 0)) {
                if (fp->next->lr >= base) parentCaller = fp->next->lr - base;
            }
        }
    }

    // =========================================================================
    // DETAILED MEMORY ANALYZER
    // =========================================================================
    static int s_SmallAllocSpamCounter = 0;

    inline void TraceMemoryOperation(const char* op, void* ptr, size_t size, uintptr_t caller, uintptr_t parent, const char* tag = nullptr) {
/*
        if (size >= 1024 * 1024) {
            WriteLog("\n[!!! FATAL ALLOC !!!] [%s] +%.2f MB (%zu bytes)\n"
                     "  -> Ptr: %p\n"
                     "  -> Direct Caller : main + 0x%lx\n"
                     "  -> Parent Caller : main + 0x%lx\n"
                     "  -> Tag/Source    : %s\n\n",
                     op, (double)size / (1024.0 * 1024.0), size, ptr, caller, parent, tag ? tag : "N/A");
            return;
        }

        if (size >= 64 * 1024) {
            WriteLog("[HEAVY ALLOC] [%s] +%.2f KB | Caller: +0x%lx | Parent: +0x%lx | Ptr: %p | %s\n",
                     op, (double)size / 1024.0, caller, parent, ptr, tag ? tag : "");
            return;
        }

        if (size >= 16 * 1024) {
            WriteLog("[MID ALLOC] [%s] +%.2f KB | Caller: +0x%lx | Parent: +0x%lx | Ptr: %p | %s\n",
                     op, (double)size / 1024.0, caller, ptr, tag ? tag : "");
            return;
        }
*/
    }

    // =========================================================================
    // SAFE CROSS-POOL RESCUE ALLOCATOR
    // =========================================================================
    inline void* SafeRescueSegaPool(void* ptr, size_t size, size_t align = 8) {
        if (ptr != nullptr || size == 0) return ptr;

        EnsureSdkAllocators();
        uintptr_t base = exl::util::GetMainModuleInfo().m_Total.m_Start;
        void* poolLarge = reinterpret_cast<void*>(base + 0x4d0eb000); // 900 MB
        void* poolSmall = reinterpret_cast<void*>(base + 0x4d0eb048); // 320 MB

        void* firstPool  = (size > 0x20000) ? poolSmall : poolLarge;
        void* secondPool = (size > 0x20000) ? poolLarge : poolSmall;

        auto tryAlloc = [&](void* pool) -> void* {
            if (align > 8 && s_StdAllocAlignFn) return s_StdAllocAlignFn(pool, size, align);
            if (s_StdAllocFn)                   return s_StdAllocFn(pool, size);
            return nullptr;
        };

        ptr = tryAlloc(firstPool);
        if (!ptr) {
            ptr = tryAlloc(secondPool);
        }

        return ptr;
    }

    // =========================================================================
    // 1. RESOURCE HEAP DISPATCH HOOK
    // =========================================================================
    HOOK_DEFINE_TRAMPOLINE(EngineHeapDispatchHook) {
        static void* Callback(uint32_t category, size_t size, const char* tag) {
            if (Config::enableFtUi && tag != nullptr && strstr(tag, "nsw") != nullptr) {
                return nullptr;
            }
            if (!Config::enableFtUi && tag != nullptr) {
                if (strstr(tag, "spr_ps4_cmn.bin") != nullptr ||
                    strstr(tag, "aet_ps4_cmn.bin") != nullptr ||
                    strstr(tag, "spr_gam_loadsc.bin") != nullptr) {
                    return nullptr;
                }
            }

            uintptr_t caller = 0, parent = 0;
            GetCallers(caller, parent);

            void* ptr = Orig(category, size, tag);
            if (ptr == nullptr && size > 0) {
                ptr = SafeRescueSegaPool(ptr, size, 8);
            }

            TraceMemoryOperation("HEAP", ptr, size, caller, parent, tag);
            return ptr;
        }
    };

    // =========================================================================
    // 2. SEGA CORE ALLOCATORS (MALLOC, CALLOC, MEMALIGN, REALLOC)
    // =========================================================================

    // MALLOC (0x0004bd80)
    HOOK_DEFINE_TRAMPOLINE(SegaAllocRouterHook) {
        static void* Callback(size_t size) {
            uintptr_t caller = 0, parent = 0;
            GetCallers(caller, parent);

            void* ptr = Orig(size);
            if (!ptr && size > 0) {
                ptr = SafeRescueSegaPool(ptr, size, 8);
            }

            TraceMemoryOperation("MALLOC", ptr, size, caller, parent);
            return ptr;
        }
    };

    // VTABLE ALLOC (0x0004c650)
    HOOK_DEFINE_TRAMPOLINE(SegaVTableAllocHook) {
        static void* Callback(uintptr_t heap_interface, size_t size, size_t p2, uintptr_t p3) {
            uintptr_t caller = 0, parent = 0;
            GetCallers(caller, parent);

            void* ptr = Orig(heap_interface, size, p2, p3);
            if (!ptr && size > 0) {
                ptr = SafeRescueSegaPool(ptr, size, 8);
            }

            TraceMemoryOperation("VTABLE", ptr, size, caller, parent);
            return ptr;
        }
    };

    // MEMALIGN (0x0004c2f0)
    HOOK_DEFINE_TRAMPOLINE(SegaMemalignHook) {
        static void* Callback(size_t size, size_t alignment) {
            uintptr_t caller = 0, parent = 0;
            GetCallers(caller, parent);

            void* ptr = Orig(size, alignment);
            if (!ptr && size > 0) {
                ptr = SafeRescueSegaPool(ptr, size, alignment);
            }

            TraceMemoryOperation("MEMALIGN", ptr, size, caller, parent);
            return ptr;
        }
    };

    // CALLOC (0x0004be40)
    HOOK_DEFINE_TRAMPOLINE(SegaCallocRouterHook) {
        static void* Callback(size_t count, size_t size) {
            uintptr_t caller = 0, parent = 0;
            GetCallers(caller, parent);

            size_t total = count * size;
            void* ptr = Orig(count, size);
            if (ptr == nullptr && total > 0) {
                ptr = SafeRescueSegaPool(ptr, total, 8);
                if (ptr) std::memset(ptr, 0, total);
            }

            TraceMemoryOperation("CALLOC", ptr, total, caller, parent);
            return ptr;
        }
    };

    // REALLOC (0x0004bec0)
    HOOK_DEFINE_TRAMPOLINE(SegaReallocRouterHook) {
        static void* Callback(uintptr_t old_ptr, size_t new_size) {
            uintptr_t caller = 0, parent = 0;
            GetCallers(caller, parent);

            void* ptr = Orig(old_ptr, new_size);
            if (ptr == nullptr && new_size > 0) {
                ptr = SafeRescueSegaPool(ptr, new_size, 8);
                if (ptr && old_ptr) {
                    EnsureSdkAllocators();
                    uintptr_t base = exl::util::GetMainModuleInfo().m_Total.m_Start;
                    void* poolLarge = reinterpret_cast<void*>(base + 0x4d0eb000);
                    void* poolSmall = reinterpret_cast<void*>(base + 0x4d0eb048);

                    uintptr_t largeStart = base + 0x14ceb000;
                    uintptr_t largeEnd   = largeStart + 0x38400000;
                    void* srcPool = (old_ptr >= largeStart && old_ptr < largeEnd) ? poolLarge : poolSmall;

                    size_t copySize = new_size;
                    if (s_StdGetSizeOfFn) {
                        size_t oldSize = s_StdGetSizeOfFn(srcPool, reinterpret_cast<const void*>(old_ptr));
                        if (oldSize > 0) copySize = std::min(oldSize, new_size);
                    }

                    std::memcpy(ptr, reinterpret_cast<void*>(old_ptr), copySize);

                    if (s_SegaFreeFn) {
                        s_SegaFreeFn(reinterpret_cast<void*>(old_ptr));
                    }
                }
            }

            TraceMemoryOperation("REALLOC", ptr, new_size, caller, parent);
            return ptr;
        }
    };

    // SIZE-DISPATCHED RESOURCE ALLOC (0x0004c3d0)
    HOOK_DEFINE_TRAMPOLINE(SegaResourceAllocRescueHook) {
        static void* Callback(size_t size) {
            void* ptr = Orig(size);
            if (!ptr && size > 0) {
                ptr = SafeRescueSegaPool(ptr, size, 8);
            }
            return ptr;
        }
    };

    // SE SAMPLE BUFFER (0x0004c010)
    HOOK_DEFINE_TRAMPOLINE(SegaAlignedAllocRescueHook) {
        static void* Callback(size_t size, size_t align) {
            void* ptr = Orig(size, align);
            if (!ptr && size > 0) {
                EnsureSdkAllocators();
                uintptr_t base = exl::util::GetMainModuleInfo().m_Total.m_Start;
                void* poolLarge = reinterpret_cast<void*>(base + 0x4d0eb000); // 900 MB

                if (s_StdAllocAlignFn) {
                    ptr = s_StdAllocAlignFn(poolLarge, size, align);
                } else if (s_StdAllocFn) {
                    ptr = s_StdAllocFn(poolLarge, size);
                }
            }
            return ptr;
        }
    };

    // =========================================================================
    // StandardAllocator SPLIT HOOKS FOR +0xb2b8c110 (4MB / 20MB OOB / 8MB SHADER)
    // =========================================================================
    HOOK_DEFINE_TRAMPOLINE(StdInitHook) {
        static void Callback(void* allocator, void* addr, size_t size) {
            uintptr_t base = exl::util::GetMainModuleInfo().m_Total.m_Start;
            void* target = reinterpret_cast<void*>(base + OFF_MAIN_128M_ALLOCATOR);

            if (allocator == target && size == MAIN_32M_TOTAL_SIZE) {
                s_Main128Alloc = allocator;
                void* gpuAddr = reinterpret_cast<uint8_t*>(addr) + MAIN_4M_CPU_SIZE;
                Orig(allocator, addr, MAIN_4M_CPU_SIZE);
                GpuSubInit(gpuAddr, MAIN_28M_GPU_SIZE);
                return;
            }
            Orig(allocator, addr, size);
        }
    };

    HOOK_DEFINE_TRAMPOLINE(StdInitBoolHook) {
        static void Callback(void* allocator, void* addr, size_t size, bool threadCache) {
            uintptr_t base = exl::util::GetMainModuleInfo().m_Total.m_Start;
            void* target = reinterpret_cast<void*>(base + OFF_MAIN_128M_ALLOCATOR);

            if (allocator == target && size == MAIN_32M_TOTAL_SIZE) {
                s_Main128Alloc = allocator;
                void* gpuAddr = reinterpret_cast<uint8_t*>(addr) + MAIN_4M_CPU_SIZE;
                Orig(allocator, addr, MAIN_4M_CPU_SIZE, threadCache);
                GpuSubInit(gpuAddr, MAIN_28M_GPU_SIZE);
                return;
            }
            Orig(allocator, addr, size, threadCache);
        }
    };

    HOOK_DEFINE_TRAMPOLINE(StdAllocAlignSplitHook) {
        static void* Callback(void* allocator, size_t size, size_t align) {
            if (s_GpuSubReady.load(std::memory_order_acquire) &&
                allocator == s_Main128Alloc &&
                align >= GPU_PAGE_SIZE) {
                void* ptr = GpuSubAlloc(size, align);
                if (ptr != nullptr) return ptr;
            }
            return Orig(allocator, size, align);
        }
    };

    HOOK_DEFINE_TRAMPOLINE(StdFreeSplitHook) {
        static void Callback(void* allocator, void* ptr) {
            if (InGpuSubPool(ptr)) {
                GpuSubFree(ptr);
                return;
            }
            Orig(allocator, ptr);
        }
    };

    HOOK_DEFINE_TRAMPOLINE(StdGetSizeOfSplitHook) {
        static size_t Callback(void* allocator, const void* ptr) {
            if (InGpuSubPool(ptr)) {
                return GpuSubGetSize(ptr);
            }
            return Orig(allocator, ptr);
        }
    };

    HOOK_DEFINE_TRAMPOLINE(StdReallocSplitHook) {
        static void* Callback(void* allocator, void* ptr, size_t newSize) {
            if (InGpuSubPool(ptr)) {
                size_t oldSize = 0;
                void* res = GpuSubTryReallocInPlace(ptr, newSize, oldSize);
                if (res != nullptr || newSize == 0) return res;

                void* moved = GpuSubAlloc(newSize, GPU_PAGE_SIZE);
                if (!moved) {
                    moved = StdAllocAlignSplitHook::Orig(allocator, newSize, GPU_PAGE_SIZE);
                }
                if (moved) {
                    std::memcpy(moved, ptr, std::min(oldSize, newSize));
                    GpuSubFree(ptr);
                }
                return moved;
            }
            return Orig(allocator, ptr, newSize);
        }
    };

    HOOK_DEFINE_TRAMPOLINE(StdFinalizeSplitHook) {
        static void Callback(void* allocator) {
            if (s_GpuSubReady.load(std::memory_order_acquire) && allocator == s_Main128Alloc) {
                GpuSubReset();
            }
            Orig(allocator);
        }
    };

    // =========================================================================
    // NVN VIRTUAL SHADER_CODE SUB-POOLING (single master KMemoryBlock)
    // =========================================================================
    static int HookedNvnMemPoolInit(void* pool, const void* builder) {
        if (builder != nullptr && s_ShaderArenaReady.load(std::memory_order_acquire)) {
            uint64_t b[8]{};
            std::memcpy(b, builder, sizeof(b));

            uint64_t  devPtr = b[1];
            uintptr_t srcMem = static_cast<uintptr_t>(b[2]);
            size_t    sz     = static_cast<size_t>(b[3]);
            uint32_t  flags  = static_cast<uint32_t>(b[4]);

            const bool isShaderNoCpu = (flags & (NVN_FLAG_CPU_NO_ACCESS | NVN_FLAG_SHADER_CODE))
                                    == (NVN_FLAG_CPU_NO_ACCESS | NVN_FLAG_SHADER_CODE);

            if (isShaderNoCpu &&
                srcMem >= s_GpuSubStart && srcMem < s_GpuSubEnd &&
                sz > 0 && sz <= SHADER_ARENA_SIZE &&
                (srcMem & (GPU_PAGE_SIZE - 1)) == 0 &&
                (sz & (GPU_PAGE_SIZE - 1)) == 0) {

                if (EnsureMasterShaderPool(devPtr)) {
                    void* dst = nullptr;
                    size_t off = 0;
                    if (ShaderArenaAlloc(pool, sz, flags, dst, off)) {
                        std::memcpy(dst, reinterpret_cast<const void*>(srcMem), sz);
                        FlushDataCache(dst, sz);
                        if (s_OrigNvnMemPoolFlush) {
                            s_OrigNvnMemPoolFlush(s_MasterShaderPoolBuf,
                                                  static_cast<ptrdiff_t>(off), sz);
                        }
                        return 1; // NVN_TRUE
                    }
                }
            }
        }
        return s_OrigNvnMemPoolInit(pool, builder);
    }

    static void HookedNvnMemPoolFin(void* pool) {
        if (ShaderArenaFreeByPool(pool)) {
            return;
        }
        s_OrigNvnMemPoolFin(pool);
    }

    static uint64_t HookedNvnMemPoolGetBufAddr(const void* pool) {
        ShaderPoolEntry e{};
        if (ShaderArenaFind(pool, e)) {
            uint64_t masterAddr = s_MasterShaderGpuAddr.load(std::memory_order_acquire);
            if (masterAddr == 0 && s_MasterPoolReady.load(std::memory_order_acquire)) {
                masterAddr = s_OrigNvnMemPoolGetBufAddr(s_MasterShaderPoolBuf);
                s_MasterShaderGpuAddr.store(masterAddr, std::memory_order_release);
            }
            return masterAddr + static_cast<uint64_t>(e.offset);
        }
        return s_OrigNvnMemPoolGetBufAddr(pool);
    }

    static size_t HookedNvnMemPoolGetSize(const void* pool) {
        ShaderPoolEntry e{};
        if (ShaderArenaFind(pool, e)) {
            return e.size;
        }
        return s_OrigNvnMemPoolGetSize(pool);
    }

    static int HookedNvnMemPoolGetFlags(const void* pool) {
        ShaderPoolEntry e{};
        if (ShaderArenaFind(pool, e)) {
            return static_cast<int>(e.flags);
        }
        return s_OrigNvnMemPoolGetFlags(pool);
    }

    static void* HookedNvnMemPoolMap(const void* pool) {
        ShaderPoolEntry e{};
        if (ShaderArenaFind(pool, e)) {
            return nullptr; // CPU_NO_ACCESS
        }
        return s_OrigNvnMemPoolMap(pool);
    }

    static void HookedNvnMemPoolFlush(const void* pool, ptrdiff_t offset, size_t size) {
        ShaderPoolEntry e{};
        if (ShaderArenaFind(pool, e)) {
            if (s_MasterPoolReady.load(std::memory_order_acquire)) {
                s_OrigNvnMemPoolFlush(s_MasterShaderPoolBuf,
                                      static_cast<ptrdiff_t>(e.offset) + offset, size);
            }
            return;
        }
        s_OrigNvnMemPoolFlush(pool, offset, size);
    }

    static void HookedNvnMemPoolInval(const void* pool, ptrdiff_t offset, size_t size) {
        ShaderPoolEntry e{};
        if (ShaderArenaFind(pool, e)) {
            if (s_MasterPoolReady.load(std::memory_order_acquire)) {
                s_OrigNvnMemPoolInval(s_MasterShaderPoolBuf,
                                      static_cast<ptrdiff_t>(e.offset) + offset, size);
            }
            return;
        }
        s_OrigNvnMemPoolInval(pool, offset, size);
    }

    static void HookedNvnMemPoolSetLabel(void* pool, const char* label) {
        ShaderPoolEntry e{};
        if (ShaderArenaFind(pool, e)) {
            return;
        }
        s_OrigNvnMemPoolSetLabel(pool, label);
    }

    static void HookedNvnBufSetStor(void* bb, const void* pool, ptrdiff_t offset, size_t size) {
        ShaderPoolEntry e{};
        if (ShaderArenaFind(pool, e)) {
            s_OrigNvnBufSetStor(bb, s_MasterShaderPoolBuf,
                                static_cast<ptrdiff_t>(e.offset) + offset, size);
            return;
        }
        s_OrigNvnBufSetStor(bb, pool, offset, size);
    }

    static void HookedNvnTexSetStor(void* tb, const void* pool, ptrdiff_t offset) {
        ShaderPoolEntry e{};
        if (ShaderArenaFind(pool, e)) {
            s_OrigNvnTexSetStor(tb, s_MasterShaderPoolBuf,
                                static_cast<ptrdiff_t>(e.offset) + offset);
            return;
        }
        s_OrigNvnTexSetStor(tb, pool, offset);
    }

    static void HookedNvnCmdAddMem(void* cmd, const void* pool, ptrdiff_t offset, size_t size) {
        ShaderPoolEntry e{};
        if (ShaderArenaFind(pool, e)) {
            s_OrigNvnCmdAddMem(cmd, s_MasterShaderPoolBuf,
                               static_cast<ptrdiff_t>(e.offset) + offset, size);
            return;
        }
        s_OrigNvnCmdAddMem(cmd, pool, offset, size);
    }

    static NvnProcFn HookedNvnDeviceGetProcAddress(void* device, const char* name) {
        NvnProcFn fn = s_OrigNvnGetProc(device, name);
        if (fn != nullptr && name != nullptr) {
            if (std::strcmp(name, "nvnMemoryPoolInitialize") == 0) {
                s_OrigNvnMemPoolInit = reinterpret_cast<NvnMemPoolInitFn>(fn);
                return reinterpret_cast<NvnProcFn>(&HookedNvnMemPoolInit);
            }
            if (std::strcmp(name, "nvnMemoryPoolFinalize") == 0) {
                s_OrigNvnMemPoolFin = reinterpret_cast<NvnMemPoolFinFn>(fn);
                return reinterpret_cast<NvnProcFn>(&HookedNvnMemPoolFin);
            }
            if (std::strcmp(name, "nvnMemoryPoolGetBufferAddress") == 0) {
                s_OrigNvnMemPoolGetBufAddr = reinterpret_cast<NvnMemPoolBufAddrFn>(fn);
                return reinterpret_cast<NvnProcFn>(&HookedNvnMemPoolGetBufAddr);
            }
            if (std::strcmp(name, "nvnMemoryPoolGetSize") == 0) {
                s_OrigNvnMemPoolGetSize = reinterpret_cast<NvnMemPoolSizeFn>(fn);
                return reinterpret_cast<NvnProcFn>(&HookedNvnMemPoolGetSize);
            }
            if (std::strcmp(name, "nvnMemoryPoolGetFlags") == 0) {
                s_OrigNvnMemPoolGetFlags = reinterpret_cast<NvnMemPoolFlagsFn>(fn);
                return reinterpret_cast<NvnProcFn>(&HookedNvnMemPoolGetFlags);
            }
            if (std::strcmp(name, "nvnMemoryPoolMap") == 0) {
                s_OrigNvnMemPoolMap = reinterpret_cast<NvnMemPoolMapFn>(fn);
                return reinterpret_cast<NvnProcFn>(&HookedNvnMemPoolMap);
            }
            if (std::strcmp(name, "nvnMemoryPoolFlushMappedRange") == 0) {
                s_OrigNvnMemPoolFlush = reinterpret_cast<NvnMemPoolRangeFn>(fn);
                return reinterpret_cast<NvnProcFn>(&HookedNvnMemPoolFlush);
            }
            if (std::strcmp(name, "nvnMemoryPoolInvalidateMappedRange") == 0) {
                s_OrigNvnMemPoolInval = reinterpret_cast<NvnMemPoolRangeFn>(fn);
                return reinterpret_cast<NvnProcFn>(&HookedNvnMemPoolInval);
            }
            if (std::strcmp(name, "nvnMemoryPoolSetDebugLabel") == 0) {
                s_OrigNvnMemPoolSetLabel = reinterpret_cast<NvnMemPoolLabelFn>(fn);
                return reinterpret_cast<NvnProcFn>(&HookedNvnMemPoolSetLabel);
            }
            if (std::strcmp(name, "nvnBufferBuilderSetStorage") == 0) {
                s_OrigNvnBufSetStor = reinterpret_cast<NvnBufSetStorFn>(fn);
                return reinterpret_cast<NvnProcFn>(&HookedNvnBufSetStor);
            }
            if (std::strcmp(name, "nvnTextureBuilderSetStorage") == 0) {
                s_OrigNvnTexSetStor = reinterpret_cast<NvnTexSetStorFn>(fn);
                return reinterpret_cast<NvnProcFn>(&HookedNvnTexSetStor);
            }
            if (std::strcmp(name, "nvnCommandBufferAddCommandMemory") == 0) {
                s_OrigNvnCmdAddMem = reinterpret_cast<NvnCmdAddMemFn>(fn);
                return reinterpret_cast<NvnProcFn>(&HookedNvnCmdAddMem);
            }
        }
        return fn;
    }

    HOOK_DEFINE_TRAMPOLINE(NvnBootstrapLoaderHook) {
        static NvnProcFn Callback(const char* name) {
            NvnProcFn fn = Orig(name);
            if (fn != nullptr && name != nullptr && std::strcmp(name, "nvnDeviceGetProcAddress") == 0) {
                s_OrigNvnGetProc = reinterpret_cast<NvnGetProcFn>(fn);
                return reinterpret_cast<NvnProcFn>(&HookedNvnDeviceGetProcAddress);
            }
            return fn;
        }
    };

    // =========================================================================
    // Replaces Sega's O(Max_ID) memory waste with strictly O(Total_Textures)
    // =========================================================================
    struct TexEntry {
        uint32_t id;
        uint32_t pad;
        const char* str_start;
        const char* str_end;
    };
    static_assert(sizeof(TexEntry) == 0x18, "TexEntry size mismatch");

    struct DBInfo {
        uint32_t count;
        uint32_t pad;
        TexEntry* entries;
    };
    static_assert(sizeof(DBInfo) == 0x10, "DBInfo size mismatch");

    static constexpr uintptr_t ADDR_INLINE_TEX_PRE_SORT  = 0x0066b2dc;
    static constexpr uintptr_t ADDR_INLINE_TEX_POST_SORT = 0x0066b510;

    static std::vector<uint32_t> s_texRestoreList;

    HOOK_DEFINE_INLINE(TexDbPreSortInlineHook) {
        static void Callback(exl::hook::InlineCtx* ctx) {
            s_texRestoreList.clear();

            uintptr_t caller_sp = reinterpret_cast<uintptr_t>(ctx) + 0x100;
            auto* dbList = *reinterpret_cast<DBInfo***>(caller_sp + 0x20);
            uint32_t dbCount = ctx->W[21];

            if (!dbList || dbCount == 0) return;

            std::vector<uint32_t> uniqueIds;
            for (uint32_t d = 0; d < dbCount; d++) {
                DBInfo* db = dbList[d];
                if (!db || db->count == 0 || !db->entries) continue;

                for (uint32_t e = 0; e < db->count; e++) {
                    uniqueIds.push_back(db->entries[e].id);
                }
            }

            if (uniqueIds.empty()) return;

            std::sort(uniqueIds.begin(), uniqueIds.end());
            uniqueIds.erase(std::unique(uniqueIds.begin(), uniqueIds.end()), uniqueIds.end());

            s_texRestoreList = uniqueIds;

            for (uint32_t d = 0; d < dbCount; d++) {
                DBInfo* db = dbList[d];
                if (!db || db->count == 0 || !db->entries) continue;

                for (uint32_t e = 0; e < db->count; e++) {
                    auto it = std::lower_bound(s_texRestoreList.begin(), s_texRestoreList.end(), db->entries[e].id);
                    db->entries[e].id = static_cast<uint32_t>(std::distance(s_texRestoreList.begin(), it));
                }
            }
        }
    };

    HOOK_DEFINE_INLINE(TexDbPostSortInlineHook) {
        static void Callback(exl::hook::InlineCtx* ctx) {
            if (s_texRestoreList.empty()) return;

            auto** sortedList = reinterpret_cast<TexEntry**>(ctx->X[23]);
            uint32_t uniqueCount = ctx->W[25];

            if (sortedList != nullptr && uniqueCount > 0) {
                for (uint32_t i = 0; i < uniqueCount; i++) {
                    TexEntry* entry = sortedList[i];
                    if (entry != nullptr && entry->id < s_texRestoreList.size()) {
                        entry->id = s_texRestoreList[entry->id];
                    }
                }
            }

            s_texRestoreList.clear();
            s_texRestoreList.shrink_to_fit();
        }
    };

    // =========================================================================
    // Prevents huge allocations if a mod uses high Object IDs
    // =========================================================================
    struct ObjEntry {
        uint8_t  pad_00[0x10];
        uint32_t id;           // offset 0x10
        uint8_t  pad_14[0x44]; // remaining bytes
    };
    static_assert(sizeof(ObjEntry) == 0x58, "ObjEntry size mismatch");

    struct ObjDBInfo {
        uint32_t  count;       // offset 0x00
        uint32_t  pad_04;
        ObjEntry* entries;     // offset 0x08
        uint8_t   pad_10[0x18];
    };
    static_assert(sizeof(ObjDBInfo) == 0x28, "ObjDBInfo size mismatch");

    static constexpr uintptr_t ADDR_INLINE_OBJ_PRE_SORT  = 0x00458570;
    static constexpr uintptr_t ADDR_INLINE_OBJ_POST_SORT = 0x00458880;

    static std::vector<uint32_t> s_objRestoreList;

    HOOK_DEFINE_INLINE(ObjDbPreSortInlineHook) {
        static void Callback(exl::hook::InlineCtx* ctx) {
            s_objRestoreList.clear();

            uintptr_t caller_sp = reinterpret_cast<uintptr_t>(ctx) + 0x100;
            auto* dbList     = *reinterpret_cast<ObjDBInfo***>(caller_sp + 0x58);
            uint32_t dbCount = *reinterpret_cast<uint32_t*>(caller_sp + 0x60);

            if (!dbList || dbCount == 0) return;

            std::vector<uint32_t> uniqueIds;
            for (uint32_t d = 0; d < dbCount; d++) {
                ObjDBInfo* db = dbList[d];
                if (!db || db->count == 0 || !db->entries) continue;

                for (uint32_t e = 0; e < db->count; e++) {
                    uniqueIds.push_back(db->entries[e].id);
                }
            }

            if (uniqueIds.empty()) return;

            std::sort(uniqueIds.begin(), uniqueIds.end());
            uniqueIds.erase(std::unique(uniqueIds.begin(), uniqueIds.end()), uniqueIds.end());

            s_objRestoreList = uniqueIds;

            for (uint32_t d = 0; d < dbCount; d++) {
                ObjDBInfo* db = dbList[d];
                if (!db || db->count == 0 || !db->entries) continue;

                for (uint32_t e = 0; e < db->count; e++) {
                    auto it = std::lower_bound(s_objRestoreList.begin(), s_objRestoreList.end(), db->entries[e].id);
                    db->entries[e].id = static_cast<uint32_t>(std::distance(s_objRestoreList.begin(), it));
                }
            }
        }
    };

    HOOK_DEFINE_INLINE(ObjDbPostSortInlineHook) {
        static void Callback(exl::hook::InlineCtx* ctx) {
            if (s_objRestoreList.empty()) return;

            auto** sortedList = reinterpret_cast<ObjEntry**>(ctx->X[23]);
            uint32_t uniqueCount = ctx->W[27];

            if (sortedList != nullptr && uniqueCount > 0) {
                for (uint32_t i = 0; i < uniqueCount; i++) {
                    ObjEntry* entry = sortedList[i];
                    if (entry != nullptr && entry->id < s_objRestoreList.size()) {
                        entry->id = s_objRestoreList[entry->id];
                    }
                }
            }

            s_objRestoreList.clear();
            s_objRestoreList.shrink_to_fit();
        }
    };

    // =========================================================================
    // 3. GPU ALLOCATOR
    // =========================================================================
    HOOK_DEFINE_TRAMPOLINE(NumberLineSetModeHook) {
        static void Callback(void* this_ptr, int mode) {
            Orig(this_ptr, 1);
        }
    };

    HOOK_DEFINE_TRAMPOLINE(NumberLineInitHook) {
        static void Callback(void* this_ptr, void* p1, void* p2, void* p3, void* p4, bool p5) {
            Orig(this_ptr, p1, p2, p3, p4, p5);
            if (s_SetGpuAllocModeFn) {
                s_SetGpuAllocModeFn(this_ptr, 1);
            }
        }
    };

    // =========================================================================
    // INITIALIZATION
    // =========================================================================
    void Init() {
        // Patch FUN_00214c70: 128 MB (0x08000000) -> 32 MB (0x02000000)
        exl::patch::CodePatcher patcher(OFF_PATCH_MEMALIGN_32M);
        patcher.WriteInst(INST_MOV_W0_32M); // mov w0, #0x02000000 -> FUN_0004c2f0
        patcher.Seek(OFF_PATCH_STDINIT_32M);
        patcher.WriteInst(INST_MOV_W2_32M); // mov w2, #0x02000000 -> StandardAllocator::Initialize

        EngineHeapDispatchHook::InstallAtOffset(0x0041cbc0);

        SegaAllocRouterHook::InstallAtOffset(0x0004bd80);
        SegaVTableAllocHook::InstallAtOffset(0x0004c650);
        SegaCallocRouterHook::InstallAtOffset(0x0004be40);
        SegaMemalignHook::InstallAtOffset(0x0004c2f0);
        SegaReallocRouterHook::InstallAtOffset(0x0004bec0);
        SegaAlignedAllocRescueHook::InstallAtOffset(0x0004c010);
        SegaResourceAllocRescueHook::InstallAtOffset(0x0004c3d0);

        // 1. (tex_db.bin)
        TexDbPreSortInlineHook::InstallAtOffset(ADDR_INLINE_TEX_PRE_SORT);
        TexDbPostSortInlineHook::InstallAtOffset(ADDR_INLINE_TEX_POST_SORT);

        // 2. (obj_db.bin)
        ObjDbPreSortInlineHook::InstallAtOffset(ADDR_INLINE_OBJ_PRE_SORT);
        ObjDbPostSortInlineHook::InstallAtOffset(ADDR_INLINE_OBJ_POST_SORT);

        uintptr_t setModeSym = ResolveSymbol("_ZN2nn3mem19NumberLineAllocator17SetAllocationModeENS1_14AllocationModeE");
        if (setModeSym) {
            s_SetGpuAllocModeFn = reinterpret_cast<SetAllocModeFn>(setModeSym);
            NumberLineSetModeHook::InstallAtFuncPtr(reinterpret_cast<decltype(&NumberLineSetModeHook::Callback)>(setModeSym));
        }

        uintptr_t initGpuSym = ResolveSymbol("_ZN2nn3mem19NumberLineAllocator10InitializeEPFPvmS2_ES2_PFvS2_S2_ES2_b");
        if (initGpuSym) {
            NumberLineInitHook::InstallAtFuncPtr(reinterpret_cast<decltype(&NumberLineInitHook::Callback)>(initGpuSym));
        }

        // StandardAllocator split for +0xb2b8c110 (4MB CPU + 20MB OOB + 8MB MASTER SHADER)
        uintptr_t initSym     = ResolveSymbol("_ZN2nn3mem17StandardAllocator10InitializeEPvm");
        uintptr_t initBoolSym = ResolveSymbol("_ZN2nn3mem17StandardAllocator10InitializeEPvmb");
        uintptr_t allocAlign  = ResolveSymbol("_ZN2nn3mem17StandardAllocator8AllocateEmm");
        uintptr_t freeSym     = ResolveSymbol("_ZN2nn3mem17StandardAllocator4FreeEPv");
        uintptr_t sizeSym     = ResolveSymbol("_ZNK2nn3mem17StandardAllocator9GetSizeOfEPKv");
        uintptr_t reallocSym  = ResolveSymbol("_ZN2nn3mem17StandardAllocator10ReallocateEPvm");
        uintptr_t finSym      = ResolveSymbol("_ZN2nn3mem17StandardAllocator8FinalizeEv");

        if ((initSym || initBoolSym) && allocAlign && freeSym) {
            if (initSym) {
                StdInitHook::InstallAtFuncPtr(reinterpret_cast<decltype(&StdInitHook::Callback)>(initSym));
            }
            if (initBoolSym) {
                StdInitBoolHook::InstallAtFuncPtr(reinterpret_cast<decltype(&StdInitBoolHook::Callback)>(initBoolSym));
            }
            StdAllocAlignSplitHook::InstallAtFuncPtr(reinterpret_cast<decltype(&StdAllocAlignSplitHook::Callback)>(allocAlign));
            StdFreeSplitHook::InstallAtFuncPtr(reinterpret_cast<decltype(&StdFreeSplitHook::Callback)>(freeSym));
            if (sizeSym) {
                StdGetSizeOfSplitHook::InstallAtFuncPtr(reinterpret_cast<decltype(&StdGetSizeOfSplitHook::Callback)>(sizeSym));
            }
            if (reallocSym) {
                StdReallocSplitHook::InstallAtFuncPtr(reinterpret_cast<decltype(&StdReallocSplitHook::Callback)>(reallocSym));
            }
            if (finSym) {
                StdFinalizeSplitHook::InstallAtFuncPtr(reinterpret_cast<decltype(&StdFinalizeSplitHook::Callback)>(finSym));
            }
        }

        uintptr_t nvnBootSym = ResolveSymbol("nvnBootstrapLoader");
        if (nvnBootSym) {
            NvnBootstrapLoaderHook::InstallAtFuncPtr(
                reinterpret_cast<decltype(&NvnBootstrapLoaderHook::Callback)>(nvnBootSym)
            );
        }
    }

} // namespace MemoryHooks
