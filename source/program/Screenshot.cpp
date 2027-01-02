#include "Screenshot.hpp"
#include "lib.hpp"
#include "fs.hpp"
#include "hid.hpp"
#include "nvn_hooks.hpp"
#include "logger.hpp"
#include "Config.hpp"

#include "imgui/imgui.h"

#include <nn/os.hpp>
#include <nvn/nvn.h>
#include <nvn/nvn_Cpp.h>
#include <nvn/nvn_CppMethods.h>

#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <zlib.h>
#include <turbojpeg.h>

// Full-quality frame capture: the swapchain texture is copied to a CPU-readable
// buffer with our own NVN command buffer (the ImGui backend already proves that
// submitting a foreign command buffer from the present hook is safe), then
// written out as a 24bpp BMP / RGB8 PNG / 4:4:4 JPEG. The copy runs before the
// ImGui overlay is drawn, so the saved image is the game frame without our UI.
//
// Hotkey: L3 + Plus held 1.1s.
// Files go to ExlSD:/MikuMikuSwitchPlugin/Screenshots/00001.<ext>, 00002.<ext>...
namespace Screenshot {
namespace {

constexpr size_t kCmdMemSize  = 0x10000;
constexpr size_t kCtrlMemSize = 0x10000;

// Separate mutexes (never nested -> no deadlock):
//  - s_gpuMutex: protects s_cmd, s_cmdPool, s_ctrlStorage, s_buf, s_bufPool, s_bufStorage, s_stagingFlags
//  - s_reqMutex: protects s_pending, s_pendingSkip, s_pendingTick, s_pendingPresentAt, s_captureRetries
//  - s_texMutex: protects s_texRecs, s_texRecCount
//  - s_bgMutex : protects s_bgRec, s_bgIds, s_bgKeyCount, s_bgActive
// If your exlaunch toolchain lacks std::mutex, swap with nn::os::Mutex / nn::os::ScopedLock.
std::mutex s_gpuMutex;
std::mutex s_reqMutex;
std::mutex s_texMutex;
std::mutex s_bgMutex;

nvn::Device *s_dev = nullptr;

nvn::CommandBuffer s_cmd;
nvn::MemoryPool     s_cmdPool;
void               *s_cmdStorage = nullptr;
void               *s_cmdRaw     = nullptr;
void               *s_ctrlStorage = nullptr;
bool                s_cmdReady   = false;

nvn::MemoryPool s_bufPool;
nvn::Buffer     s_buf;
void           *s_bufStorage = nullptr;
void           *s_bufRaw     = nullptr;
size_t          s_bufSize    = 0;
bool            s_bufReady   = false;
// Set when a copy silently fails to land in the GPU-cached staging pool; the
// retry rebuilds the pool with GPU_UNCACHED so the copy-engine writes bypass
// the cache and become CPU-visible (that is what kPoolReadbackFlags is for).
// 0 = pool has not been created yet (use kPoolCacheFlags).
int             s_stagingFlags = 0;
bool            s_lastCopyLanded = false;
char            s_captureErr[32] = "";

// One-shot copy-pipeline self test (buffer -> buffer GPU copy + read back).
int             s_testResult  = -1;   // -1 not run, 1 ok, 0 fail
char            s_testInfo[128] = "notrun";
bool            s_useDriverStorage = false;

char s_dir[128];
bool s_dirReady = false;

std::atomic<bool> s_toastActive{false};
char              s_toast[192];
std::atomic<u64>  s_toastStart{0};
std::mutex        s_toastMutex;

bool  s_pending  = false;
// Requests come from two places: the hotkey (polled in OnPresent) and the
// [SNAP] triangle check in the watch task update (game thread).  A request made
// on the game thread can sit pending for a long time if the game stops
// presenting frames (menu transition, pause); when presents resume it would
// then shoot the stale tail of the old screen (e.g. a screenshot of the menu
// you left a minute ago).  Stamp every request and drop it if it aged out.
u64   s_pendingTick       = 0;
u32   s_pendingPresentAt  = 0;
std::atomic<u32> s_presentCount{0};
// Proved on device: the first present after a request still carries the frame
// that was already on screen (the engine's present lags a frame behind, and
// after a menu wake-up that "already on screen" frame is the *old* screen --
// PV-sel showing up in a main-menu shot).  Skip that present, copy the next.
u32   s_pendingSkip       = 0;
// Retries when Capture's poison check shows the GPU copy never landed.
u32   s_captureRetries    = 0;
// Last capture latency, written to diag.txt.
u32   s_lastCapturePresents = 0;
u64   s_lastCaptureTicks    = 0;
// Set when the loading layer stops (kept for reference only; the present-time
// capture always copies the frame that is being presented right now).
u64   s_sceneChangeTick = 0;
unsigned s_acqCount = 0;
u64   s_lastTick = 0;
float s_hold     = 0.0f;
bool  s_armed    = true;

// Shutter sound on every capture.  The engine's snapshot SE is named
// "sys_camera_shutter" (string @0xad9e02; the watch task calls
// PlaySoundEffect(1, "sys_camera_shutter", 1.0)) -- an SE, not the BGM path
// "rom/sound/bgm/screenshot.ogg" (that one is only what the SE maps to, and it
// runs on the BGM channel, which would cut the song).
using PlaySoundFn = int32_t (*)(int32_t queue, const char *name, float volume);
static PlaySoundFn s_playSound = nullptr;
static constexpr uintptr_t ADDR_PLAY_SOUND = 0x00607DC0;

inline size_t AlignUp(size_t x, size_t a) { return (x + (a - 1)) & ~(a - 1); }

static bool EqualsIgnoreCase(const char *a, const char *b) {
    while (*a && *b) {
        if (std::tolower((unsigned char)*a) != std::tolower((unsigned char)*b)) return false;
        ++a; ++b;
    }
    return *a == *b;
}

static bool HasShotExtension(const char *ext) {
    return EqualsIgnoreCase(ext, "bmp") || EqualsIgnoreCase(ext, "png") ||
           EqualsIgnoreCase(ext, "jpg") || EqualsIgnoreCase(ext, "jpeg");
}

static void PlayShutterSound() {
    if (s_playSound != nullptr) s_playSound(1, "sys_camera_shutter", 1.0f);
}

void *AllocAligned(size_t size, size_t align, void **rawOut) {
    void *raw = malloc(size + align - 1);
    if (raw == nullptr) return nullptr;
    *rawOut = raw;
    return reinterpret_cast<void *>(AlignUp(reinterpret_cast<uintptr_t>(raw), align));
}

bool CreatePool(nvn::MemoryPool *pool, void *storage, size_t size, int flags) {
    nvn::MemoryPoolBuilder b;
    b.SetDefaults()
        .SetDevice(s_dev)
        .SetFlags(flags)
        .SetStorage(storage, size);
    return pool->Initialize(&b) != 0;
}

constexpr int kPoolCacheFlags = (int)nvn::MemoryPoolFlags::CPU_UNCACHED |
                                (int)nvn::MemoryPoolFlags::GPU_CACHED;
// GPU_UNCACHED: the GPU (copy engine) writes this buffer and the CPU reads it
// back right after the fence -- bypassing both caches.
constexpr int kPoolReadbackFlags = (int)nvn::MemoryPoolFlags::CPU_UNCACHED |
                                   (int)nvn::MemoryPoolFlags::GPU_UNCACHED;

// Caller must hold s_gpuMutex.
bool EnsureCmd() {
    if (s_cmdReady) return true;
    if (s_dev == nullptr) return false;

    s_cmdStorage  = AllocAligned(kCmdMemSize, 0x1000, &s_cmdRaw);
    s_ctrlStorage = malloc(kCtrlMemSize);
    if (s_cmdStorage == nullptr || s_ctrlStorage == nullptr) return false;
    memset(s_cmdStorage, 0, kCmdMemSize);

    if (!CreatePool(&s_cmdPool, s_cmdStorage, kCmdMemSize, kPoolCacheFlags)) return false;
    if (s_cmd.Initialize(s_dev) == 0) return false;
    s_cmd.SetDebugLabel("ScreenshotCmd");

    s_cmdReady = true;
    return true;
}

// Caller must hold s_gpuMutex.
void DestroyStaging() {
    if (!s_bufReady) return;
    s_buf.Finalize();
    s_bufPool.Finalize();
    if (s_bufRaw != nullptr) { free(s_bufRaw); s_bufRaw = nullptr; }
    s_bufStorage = nullptr;
    s_bufReady = false;
    s_bufSize  = 0;
}

// Caller must hold s_gpuMutex.
bool EnsureStaging(size_t need) {
    if (s_bufReady && s_bufSize >= need) return true;

    DestroyStaging();

    const size_t size = AlignUp(need, 0x1000);
    if (s_useDriverStorage) {
        s_bufStorage = nullptr;             // let NVN allocate (GPU-writable)
    } else {
        s_bufStorage = AllocAligned(size, 0x1000, &s_bufRaw);
        if (s_bufStorage == nullptr) return false;
        memset(s_bufStorage, 0, size);
    }

    if (s_stagingFlags == 0) s_stagingFlags = kPoolCacheFlags;
    if (!CreatePool(&s_bufPool, s_bufStorage, size, s_stagingFlags)) {
        // Do NOT call Finalize() on a pool whose Initialize() failed.
        if (s_bufRaw != nullptr) { free(s_bufRaw); s_bufRaw = nullptr; }
        s_bufStorage = nullptr;
        return false;
    }

    nvn::BufferBuilder bb;
    bb.SetDefaults().SetDevice(s_dev).SetStorage(&s_bufPool, 0, size);
    if (s_buf.Initialize(&bb) == 0) {
        s_bufPool.Finalize();
        if (s_bufRaw != nullptr) { free(s_bufRaw); s_bufRaw = nullptr; }
        s_bufStorage = nullptr;
        return false;
    }

    s_bufSize  = size;
    s_bufReady = true;
    return true;
}

unsigned s_next = 1;

void ResolveDir() {
    if (s_dirReady) return;
    s_dirReady = true;

    // Same folder the plugin already uses for its config/data.
    nn::fs::CreateDirectory("ExlSD:/MikuMikuSwitchPlugin");
    strcpy(s_dir, "ExlSD:/MikuMikuSwitchPlugin/Screenshots");
    nn::fs::CreateDirectory(s_dir);

    // Continue numbering after the highest existing file so nothing is
    // overwritten across reboots. Names are short (NNNNN.bmp) so a future
    // "random screenshot" loader only needs one directory entry at a time.
    nn::fs::DirectoryHandle dh;
    if (R_SUCCEEDED(nn::fs::OpenDirectory(&dh, s_dir, nn::fs::OpenDirectoryMode_File))) {
        s64 count = 0;
        nn::fs::DirectoryEntry e;
        unsigned maxIdx = 0;
        while (R_SUCCEEDED(nn::fs::ReadDirectory(&count, &e, dh, 1)) && count > 0) {
            const char *p = e.m_Name;
            unsigned v = 0;
            int digits = 0;
            while (*p >= '0' && *p <= '9' && digits < 9) { v = v * 10 + (unsigned)(*p - '0'); ++p; ++digits; }
            if (digits > 0 && *p == '.' && v > maxIdx) maxIdx = v;
        }
        nn::fs::CloseDirectory(dh);
        s_next = maxIdx + 1;
    }
}

// 24bpp BMP, bottom-up (positive height). src is tightly packed w*h*4.
bool WriteBmp(const uint8_t *src, int w, int h, bool srcIsBgra, const char *nameBuf, size_t nameLen) {
    (void)nameLen;
    if (src == nullptr || w <= 0 || h <= 0) return false;
    const int rowBytes = w * 3;
    const int pad      = (4 - (rowBytes & 3)) & 3;
    const int fileRow  = rowBytes + pad;
    const uint32_t imgSize  = (uint32_t)fileRow * (uint32_t)h;
    const uint32_t fileSize = 54u + imgSize;

    char path[192];
    snprintf(path, sizeof(path), "%s/%s", s_dir, nameBuf);

    nn::fs::DeleteFile(path);
    if (R_FAILED(nn::fs::CreateFile(path, (s64)fileSize))) return false;

    nn::fs::FileHandle fh;
    if (R_FAILED(nn::fs::OpenFile(&fh, path, nn::fs::OpenMode_Write))) return false;
    const auto opt = nn::fs::WriteOption::CreateOption(nn::fs::WriteOptionFlag_Flush);

    uint8_t hdr[54];
    memset(hdr, 0, sizeof(hdr));
    hdr[0] = 'B'; hdr[1] = 'M';
    *(uint32_t *)(hdr + 2)  = fileSize;
    *(uint32_t *)(hdr + 10) = 54;
    *(uint32_t *)(hdr + 14) = 40;
    *(int32_t  *)(hdr + 18) = w;
    *(int32_t  *)(hdr + 22) = h;
    *(uint16_t *)(hdr + 26) = 1;
    *(uint16_t *)(hdr + 28) = 24;
    *(uint32_t *)(hdr + 34) = imgSize;
    if (R_FAILED(nn::fs::WriteFile(fh, 0, hdr, 54, opt))) {
        nn::fs::CloseFile(fh);
        return false;
    }

    constexpr int kBatchRows = 32;
    uint8_t *batch = (uint8_t *)malloc((size_t)fileRow * kBatchRows);
    if (batch == nullptr) { nn::fs::CloseFile(fh); return false; }

    bool ok = true;
    for (int y0 = 0; y0 < h && ok; y0 += kBatchRows) {
        const int rows = (h - y0) < kBatchRows ? (h - y0) : kBatchRows;
        uint8_t *out = batch;
        for (int r = 0; r < rows; ++r) {
            // NVN copies rows bottom-up (GPU origin is bottom-left), and a
            // positive-height BMP is also stored bottom-up, so no flip here.
            const int sy = y0 + r;
            const uint8_t *s = src + (size_t)sy * w * 4;
            for (int x = 0; x < w; ++x) {
                out[0] = srcIsBgra ? s[0] : s[2];     // B
                out[1] = s[1];                        // G
                out[2] = srcIsBgra ? s[2] : s[0];     // R
                s += 4;
                out += 3;
            }
            if (pad) { memset(out, 0, pad); out += pad; }
        }
        const u64 off = 54u + (u64)y0 * (u64)fileRow;
        if (R_FAILED(nn::fs::WriteFile(fh, (s64)off, batch, (u64)(out - batch), opt))) ok = false;
    }

    free(batch);
    nn::fs::CloseFile(fh);
    return ok;
}

// ---------------------------------------------------------------------------
// Helpers for PNG and JPEG output.
// ---------------------------------------------------------------------------
static void PutBE32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);  p[3] = (uint8_t)v;
}

static bool WriteFileBuffer(const char *nameBuf, const uint8_t *data, size_t len) {
    char path[192];
    snprintf(path, sizeof(path), "%s/%s", s_dir, nameBuf);
    nn::fs::DeleteFile(path);
    if (R_FAILED(nn::fs::CreateFile(path, (s64)len))) return false;
    nn::fs::FileHandle fh;
    if (R_FAILED(nn::fs::OpenFile(&fh, path, nn::fs::OpenMode_Write))) return false;
    const auto opt = nn::fs::WriteOption::CreateOption(nn::fs::WriteOptionFlag_Flush);
    const Result rc = nn::fs::WriteFile(fh, 0, data, (u64)len, opt);
    nn::fs::CloseFile(fh);
    return R_SUCCEEDED(rc);
}

static uint32_t s_crcTab[256];
static bool     s_crcInit = false;

static void CrcInit() {
    if (s_crcInit) return;
    for (uint32_t n = 0; n < 256; ++n) {
        uint32_t c = n;
        for (int k = 0; k < 8; ++k) c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
        s_crcTab[n] = c;
    }
    s_crcInit = true;
}

static uint32_t Crc32(uint32_t crc, const void *data, size_t len) {
    CrcInit();
    const uint8_t *p = reinterpret_cast<const uint8_t *>(data);
    crc = ~crc;
    while (len--) crc = s_crcTab[(crc ^ *p++) & 0xFF] ^ (crc >> 8);
    return ~crc;
}

// Streaming PNG writer: compresses row-by-row with deflate() into a linked list
// of 128 KiB blocks (no 10.5 MB raw buffer, no 10.5 MB compressBound buffer,
// no giant contiguous realloc, no final file-copy buffer).
bool WritePng(const uint8_t *src, int w, int h, bool srcIsBgra,
              const char *nameBuf, size_t nameLen) {
    (void)nameLen;
    if (src == nullptr || w <= 0 || h <= 0) return false;

    constexpr size_t kPngBlkSize = 128u * 1024u;
    struct PngBlk {
        PngBlk *next;
        size_t  len;
        uint8_t data[kPngBlkSize];
    };

    const size_t stride = (size_t)w * 3;
    const size_t rowRaw = stride + 1;

    uint8_t *rowBuf  = (uint8_t *)malloc(stride);
    uint8_t *prevBuf = (uint8_t *)malloc(stride);
    uint8_t *filtBuf = (uint8_t *)malloc(rowRaw);
    PngBlk  *head    = (PngBlk *)malloc(sizeof(PngBlk));
    if (rowBuf == nullptr || prevBuf == nullptr || filtBuf == nullptr || head == nullptr) {
        free(rowBuf); free(prevBuf); free(filtBuf); free(head);
        return false;
    }
    head->next = nullptr;
    head->len  = 0;
    PngBlk *tail = head;

    auto freeBlocks = [&]() {
        while (head != nullptr) {
            PngBlk *nx = head->next;
            free(head);
            head = nx;
        }
        tail = nullptr;
    };

    z_stream strm{};
    if (deflateInit(&strm, 6) != Z_OK) {
        free(rowBuf); free(prevBuf); free(filtBuf); freeBlocks();
        return false;
    }

    size_t totalIdat = 0;
    bool ok = true;

    auto drain = [&](int flush) -> int {
        for (;;) {
            if (tail->len == kPngBlkSize) {
                PngBlk *nb = (PngBlk *)malloc(sizeof(PngBlk));
                if (nb == nullptr) { ok = false; return Z_MEM_ERROR; }
                nb->next = nullptr;
                nb->len  = 0;
                tail->next = nb;
                tail = nb;
            }
            const size_t avail = kPngBlkSize - tail->len;
            strm.next_out  = tail->data + tail->len;
            strm.avail_out = (uInt)avail;
            const int rc = deflate(&strm, flush);
            const size_t wrote = avail - (size_t)strm.avail_out;
            tail->len += wrote;
            totalIdat += wrote;

            if (rc == Z_STREAM_END) return rc;
            if (rc != Z_OK && rc != Z_BUF_ERROR) { ok = false; return rc; }
            if (flush == Z_NO_FLUSH && strm.avail_in == 0) return rc;
            if (wrote == 0 && strm.avail_out > 0) { ok = false; return rc; }
        }
    };

    for (int y = 0; y < h && ok; ++y) {              // PNG is top-down; src is bottom-up
        const uint8_t *s = src + (size_t)(h - 1 - y) * (size_t)w * 4;
        for (int x = 0; x < w; ++x) {
            rowBuf[x * 3 + 0] = srcIsBgra ? s[2] : s[0];
            rowBuf[x * 3 + 1] = s[1];
            rowBuf[x * 3 + 2] = srcIsBgra ? s[0] : s[2];
            s += 4;
        }
        // Per-row filter with the smallest sum of absolute signed values (the
        // standard heuristic) -- a big win over filter 0 on 3D frames.
        const uint8_t *prev = (y > 0) ? prevBuf : nullptr;   // previous ORIGINAL row (spec prediction)
        int bestF = 0; long bestCost = -1;
        for (int f = 0; f < 5; ++f) {
            long cost = 0;
            for (size_t i = 0; i < stride; ++i) {
                const int a = (i >= 3) ? rowBuf[i - 3] : 0;
                const int b = prev ? prev[i] : 0;
                const int c = (prev && i >= 3) ? prev[i - 3] : 0;
                int v = rowBuf[i];
                if (f == 1) v -= a;
                else if (f == 2) v -= b;
                else if (f == 3) v -= (a + b) >> 1;
                else if (f == 4) {
                    const int pp = a + b - c;
                    const int pa = pp > a ? pp - a : a - pp;
                    const int pb = pp > b ? pp - b : b - pp;
                    const int pc = pp > c ? pp - c : c - pp;
                    v -= (pa <= pb && pa <= pc) ? a : (pb <= pc ? b : c);
                }
                cost += (v < 0) ? -v : v;
            }
            if (bestCost < 0 || cost < bestCost) { bestCost = cost; bestF = f; }
        }
        filtBuf[0] = (uint8_t)bestF;
        uint8_t *o = filtBuf + 1;
        for (size_t i = 0; i < stride; ++i) {
            const int a = (i >= 3) ? rowBuf[i - 3] : 0;
            const int b = prev ? prev[i] : 0;
            const int c = (prev && i >= 3) ? prev[i - 3] : 0;
            int v = rowBuf[i];
            if (bestF == 1) v -= a;
            else if (bestF == 2) v -= b;
            else if (bestF == 3) v -= (a + b) >> 1;
            else if (bestF == 4) {
                const int pp = a + b - c;
                const int pa = pp > a ? pp - a : a - pp;
                const int pb = pp > b ? pp - b : b - pp;
                const int pc = pp > c ? pp - c : c - pp;
                v -= (pa <= pb && pa <= pc) ? a : (pb <= pc ? b : c);
            }
            o[i] = (uint8_t)v;
        }
        memcpy(prevBuf, rowBuf, stride);

        strm.next_in  = filtBuf;
        strm.avail_in = (uInt)rowRaw;
        drain(Z_NO_FLUSH);
    }

    if (ok) {
        strm.next_in  = nullptr;
        strm.avail_in = 0;
        ok = (drain(Z_FINISH) == Z_STREAM_END);
    }

    deflateEnd(&strm);
    free(rowBuf);
    free(prevBuf);
    free(filtBuf);

    if (!ok || totalIdat == 0 || totalIdat > 0xFFFFFFFFull) {
        freeBlocks();
        return false;
    }

    // PNG layout: sig(8) + IHDR(25) + IDAT_hdr(8) + IDAT_data(totalIdat) + IDAT_crc(4) + IEND(12)
    const u64 fileSize = 8u + 25u + 8u + (u64)totalIdat + 4u + 12u;

    char path[192];
    snprintf(path, sizeof(path), "%s/%s", s_dir, nameBuf);
    nn::fs::DeleteFile(path);
    if (R_FAILED(nn::fs::CreateFile(path, (s64)fileSize))) {
        freeBlocks();
        return false;
    }

    nn::fs::FileHandle fh;
    if (R_FAILED(nn::fs::OpenFile(&fh, path, nn::fs::OpenMode_Write))) {
        freeBlocks();
        return false;
    }
    const auto opt = nn::fs::WriteOption::CreateOption(nn::fs::WriteOptionFlag_Flush);

    u64 off = 0;
    auto writeChunk = [&](const void *data, size_t len) -> bool {
        if (!ok || len == 0) return ok;
        if (R_FAILED(nn::fs::WriteFile(fh, (s64)off, data, (u64)len, opt))) {
            ok = false;
            return false;
        }
        off += (u64)len;
        return true;
    };

    static const uint8_t sig[8] = { 137, 80, 78, 71, 13, 10, 26, 10 };
    writeChunk(sig, 8);

    uint8_t ihdrChunk[25];
    PutBE32(ihdrChunk, 13u);
    memcpy(ihdrChunk + 4, "IHDR", 4);
    PutBE32(ihdrChunk + 8,  (uint32_t)w);
    PutBE32(ihdrChunk + 12, (uint32_t)h);
    ihdrChunk[16] = 8; ihdrChunk[17] = 2; ihdrChunk[18] = 0; ihdrChunk[19] = 0; ihdrChunk[20] = 0;
    PutBE32(ihdrChunk + 21, Crc32(0, ihdrChunk + 4, 17));
    writeChunk(ihdrChunk, sizeof(ihdrChunk));

    uint8_t idatHdr[8];
    PutBE32(idatHdr, (uint32_t)totalIdat);
    memcpy(idatHdr + 4, "IDAT", 4);
    writeChunk(idatHdr, sizeof(idatHdr));

    uint32_t idatCrc = Crc32(0, "IDAT", 4);
    for (PngBlk *b = head; b != nullptr && ok; b = b->next) {
        if (b->len == 0) continue;
        idatCrc = Crc32(idatCrc, b->data, b->len);
        writeChunk(b->data, b->len);
    }

    uint8_t crcBuf[4];
    PutBE32(crcBuf, idatCrc);
    writeChunk(crcBuf, sizeof(crcBuf));

    uint8_t iendChunk[12];
    PutBE32(iendChunk, 0u);
    memcpy(iendChunk + 4, "IEND", 4);
    PutBE32(iendChunk + 8, Crc32(0, "IEND", 4));
    writeChunk(iendChunk, sizeof(iendChunk));

    nn::fs::CloseFile(fh);
    freeBlocks();
    return ok;
}

// PNG -> top-down RGB (malloc'd).  Color type 2 (RGB8), non-interlaced, filters 0..4.
static bool DecodePng(const uint8_t *file, size_t n, int &w, int &h, uint8_t **rgbOut) {
    static const uint8_t sig[8] = { 137, 80, 78, 71, 13, 10, 26, 10 };
    if (n < 8 || memcmp(file, sig, 8) != 0) return false;
    size_t off = 8;
    int width = 0, height = 0;
    uint8_t *idat = nullptr; size_t idatLen = 0, idatCap = 0;
    while (off + 12 <= n) {
        const uint32_t len = ((uint32_t)file[off] << 24) | ((uint32_t)file[off + 1] << 16) |
                             ((uint32_t)file[off + 2] << 8) | (uint32_t)file[off + 3];
        if (off + 12 + len > n) break;
        const char *type = reinterpret_cast<const char *>(file + off + 4);
        const uint8_t *data = file + off + 8;
        if (memcmp(type, "IHDR", 4) == 0 && len >= 13) {
            width  = (int)(((uint32_t)data[0] << 24) | ((uint32_t)data[1] << 16) | ((uint32_t)data[2] << 8) | data[3]);
            height = (int)(((uint32_t)data[4] << 24) | ((uint32_t)data[5] << 16) | ((uint32_t)data[6] << 8) | data[7]);
            // Require 8-bit RGB, non-interlaced (data[12] == 0).
            if (data[8] != 8 || data[9] != 2 || data[12] != 0) { free(idat); return false; }
        } else if (memcmp(type, "IDAT", 4) == 0) {
            if (idatLen + len > idatCap) {
                size_t nc = idatCap ? idatCap : 65536;
                while (nc < idatLen + len) nc *= 2;
                uint8_t *np = (uint8_t *)realloc(idat, nc);
                if (np == nullptr) { free(idat); return false; }
                idat = np; idatCap = nc;
            }
            memcpy(idat + idatLen, data, len);
            idatLen += len;
        } else if (memcmp(type, "IEND", 4) == 0) {
            break;
        }
        off += 12 + len;
    }
    if (width <= 0 || height <= 0 || width > 16384 || height > 16384 || idatLen < 6) { free(idat); return false; }
    const size_t stride = (size_t)width * 3;
    const size_t rawLen = (size_t)height * (stride + 1);
    uint8_t *rawBuf = (uint8_t *)malloc(rawLen);
    uint8_t *rgb    = (uint8_t *)malloc(stride * (size_t)height);
    uLongf got = (uLongf)rawLen;
    if (rawBuf == nullptr || rgb == nullptr ||
        uncompress(rawBuf, &got, idat, (uLong)idatLen) != Z_OK || got != (uLongf)rawLen) {
        free(rawBuf); free(rgb); free(idat);
        return false;
    }
    for (int y = 0; y < height; ++y) {
        const uint8_t *in = rawBuf + (size_t)y * (stride + 1);
        const int f = in[0];
        if (f < 0 || f > 4) { free(rawBuf); free(rgb); free(idat); return false; }
        const uint8_t *srcRow = in + 1;
        uint8_t *dstRow = rgb + (size_t)y * stride;
        const uint8_t *prev = (y > 0) ? (rgb + (size_t)(y - 1) * stride) : nullptr;
        for (size_t x = 0; x < stride; ++x) {
            const int a = (x >= 3) ? dstRow[x - 3] : 0;
            const int b = prev ? prev[x] : 0;
            const int c = (prev && x >= 3) ? prev[x - 3] : 0;
            int v = srcRow[x];
            switch (f) {
                case 1: v += a; break;
                case 2: v += b; break;
                case 3: v += (a + b) >> 1; break;
                case 4: {
                    const int pp = a + b - c;
                    const int pa = pp > a ? pp - a : a - pp;
                    const int pb = pp > b ? pp - b : b - pp;
                    const int pc = pp > c ? pp - c : c - pp;
                    v += (pa <= pb && pa <= pc) ? a : (pb <= pc ? b : c);
                    break;
                }
                default: break;
            }
            dstRow[x] = (uint8_t)v;
        }
    }
    free(rawBuf); free(idat);
    *rgbOut = rgb; w = width; h = height;
    return true;
}

// ---------------------------------------------------------------------------
// JPEG via libjpeg-turbo (TurboJPEG), 4:4:4.
// Uses TJFLAG_BOTTOMUP to read straight from the bottom-up NVN staging buffer
// without allocating a second full-frame w*h*4 copy (~14.1 MB saved at 2K).
// ---------------------------------------------------------------------------
bool WriteJpg(const uint8_t *src, int w, int h, bool srcIsBgra,
              const char *nameBuf, size_t nameLen) {
    (void)nameLen;
    if (src == nullptr || w <= 0 || h <= 0) return false;

    tjhandle hnd = tjInitCompress();
    if (hnd == nullptr) return false;

    unsigned char *jbuf = nullptr;
    unsigned long  jlen = 0;
    const int pf = srcIsBgra ? TJPF_BGRA : TJPF_RGBA;
    const int quality = Config::screenshotJpegQuality;
    const int rc = tjCompress2(
        hnd,
        const_cast<unsigned char *>(src),
        w, w * 4, h, pf,
        &jbuf, &jlen, TJSAMP_444, quality,
        TJFLAG_FASTDCT | TJFLAG_BOTTOMUP
    );
    tjDestroy(hnd);
    if (rc != 0 || jbuf == nullptr) {
        if (jbuf != nullptr) tjFree(jbuf);
        return false;
    }
    const bool ok = WriteFileBuffer(nameBuf, jbuf, (size_t)jlen);
    tjFree(jbuf);
    return ok;
}

// JPEG -> top-down RGB (malloc'd), for the loading bg.
static bool DecodeJpg(const uint8_t *file, size_t n, int &wOut, int &hOut, uint8_t **rgbOut) {
    tjhandle hnd = tjInitDecompress();
    if (hnd == nullptr) return false;
    int jw = 0, jh = 0, subsamp = 0, cs = 0;
    if (tjDecompressHeader3(hnd, file, (unsigned long)n, &jw, &jh, &subsamp, &cs) != 0 ||
        jw <= 0 || jh <= 0 || jw > 16384 || jh > 16384) {
        tjDestroy(hnd);
        return false;
    }
    uint8_t *rgb = (uint8_t *)malloc((size_t)jw * jh * 3);
    if (rgb == nullptr) { tjDestroy(hnd); return false; }
    const int rc = tjDecompress2(hnd, file, (unsigned long)n, rgb, jw, jw * 3, jh, TJPF_RGB, TJFLAG_FASTDCT);
    tjDestroy(hnd);
    if (rc != 0) { free(rgb); return false; }
    *rgbOut = rgb; wOut = jw; hOut = jh;
    return true;
}

void SetToast(const char *fmt, const char *arg) {
    {
        std::lock_guard<std::mutex> lock(s_toastMutex);
        snprintf(s_toast, sizeof(s_toast), fmt, arg ? arg : "");
    }
    s_toastStart.store((u64)nn::os::GetSystemTick().GetInt64Value(), std::memory_order_release);
    s_toastActive.store(true, std::memory_order_release);
}

// Caller must hold s_gpuMutex.
// Buffer->buffer GPU copy in host memory, with queue->Finish(): this is the
// combination proven to work on-device (fence+WaitSync did not make the GPU
// writes CPU-visible; Finish does).
bool RunSelfTest(nvn::Queue *queue) {
    const size_t sz = 0x1000;
    void *raw = nullptr;
    void *storage = AllocAligned(sz, 0x1000, &raw);
    if (storage == nullptr) { strcpy(s_testInfo, "allocfail"); return false; }
    memset(storage, 0, sz);
    uint8_t *cpu = reinterpret_cast<uint8_t *>(storage);
    memset(cpu, 0xAB, 64);

    nvn::MemoryPool pool;
    nvn::MemoryPoolBuilder pb;
    pb.SetDefaults().SetDevice(s_dev)
      .SetFlags(kPoolCacheFlags)
      .SetStorage(storage, sz);
    if (!pool.Initialize(&pb)) { strcpy(s_testInfo, "poolfail"); free(raw); return false; }

    nvn::Buffer buf;
    nvn::BufferBuilder bb;
    bb.SetDefaults().SetDevice(s_dev).SetStorage(&pool, 0, sz);
    if (!buf.Initialize(&bb)) { strcpy(s_testInfo, "buffail"); pool.Finalize(); free(raw); return false; }

    const nvn::BufferAddress base = buf.GetAddress();
    s_cmd.AddCommandMemory(&s_cmdPool, 0, kCmdMemSize);
    s_cmd.AddControlMemory(s_ctrlStorage, kCtrlMemSize);
    s_cmd.BeginRecording();
    s_cmd.CopyBufferToBuffer(base, base + 0x200, 64, nvn::CopyFlags(0));
    const nvn::CommandHandle h = s_cmd.EndRecording();
    if (h == 0) { strcpy(s_testInfo, "recfail"); buf.Finalize(); pool.Finalize(); free(raw); return false; }

    queue->SubmitCommands(1, &h);
    queue->Finish();

    const uint8_t *px = cpu + 0x200;
    snprintf(s_testInfo, sizeof(s_testInfo), "px=%02x%02x%02x%02x", px[0], px[1], px[2], px[3]);
    const bool ok = (px[0] == 0xAB);
    if (ok) strcpy(s_testInfo, "OK");

    buf.Finalize();
    pool.Finalize();
    free(raw);
    return ok;
}

// 4 KiB pseudo-random pattern written into the staging buffer before a copy.
// If it survives Finish(), the copy silently did not land and the buffer still
// holds the previous capture -- writing that file would "save the screenshot
// you already took", which is exactly the on-device bug.
constexpr size_t kPoisonLen = 4096;
static inline uint8_t PoisonByte(size_t i) { return (uint8_t)(i * 73u + 11u); }

static bool FailCapture(const char *reason) {
    snprintf(s_captureErr, sizeof(s_captureErr), "%s", reason);
    SetToast("Screenshot FAILED (%s)", s_captureErr);
    return false;
}

bool Capture(const nvn::Texture *tex, nvn::Queue *presentQueue) {
    s_captureErr[0] = '\0';
    s_lastCopyLanded = false;

    if (tex == nullptr) return FailCapture("tex=null");

    // Copy on the queue that is presenting this very frame: only there is the
    // copy ordered after the engine's render commands.  GetQueue() returns the
    // first queue ever seen, which need not be the one drawing this screen.
    auto *queue = presentQueue;
    if (queue == nullptr) queue = reinterpret_cast<nvn::Queue *>(nvn_hooks::GetQueue());
    if (queue == nullptr) return FailCapture("queue=null");

    const int w = tex->GetWidth();
    const int h = tex->GetHeight();
    if (w <= 0 || h <= 0) return FailCapture("bad_size");

    const nvn::Format::Enum fmt = (nvn::Format::Enum)tex->GetFormat();
    const bool srcIsBgra = (fmt == nvn::Format::BGRA8) || (fmt == nvn::Format::BGRX8) ||
                           (fmt == nvn::Format::BGRA8_SRGB) || (fmt == nvn::Format::BGRX8_SRGB);
    const bool srcIsRgba = (fmt == nvn::Format::RGBA8) || (fmt == nvn::Format::RGBA8_SRGB);
    (void)srcIsRgba;

    std::lock_guard<std::mutex> lock(s_gpuMutex);
    if (!EnsureCmd()) return FailCapture("cmd_init");

    // Run the copy self-test first: it decides whether the staging buffer should
    // be host- or driver-allocated.
    if (s_testResult < 0) {
        s_testResult = RunSelfTest(queue) ? 1 : 0;
    }

    if (!EnsureStaging((size_t)w * h * 4)) return FailCapture("staging_oom");

    nvn::CopyRegion region = { 0, 0, 0, w, h, 1 };

    uint8_t *mapped = nullptr;
    for (int attempt = 0; attempt < 2; ++attempt) {
        mapped = reinterpret_cast<uint8_t *>(s_buf.Map());
        if (mapped == nullptr) return FailCapture("map_null");
        for (size_t i = 0; i < kPoisonLen; ++i) mapped[i] = PoisonByte(i);

        s_cmd.AddCommandMemory(&s_cmdPool, 0, kCmdMemSize);
        s_cmd.AddControlMemory(s_ctrlStorage, kCtrlMemSize);
        s_cmd.BeginRecording();
        // NULL view = the texture's own view; this is the form used by NVN copy
        // tests (a synthetic view can be rejected for window textures).
        s_cmd.SetCopyRowStride(w * 4);          // explicit tightly-packed stride
        s_cmd.CopyTextureToBuffer(tex, nullptr, &region, s_buf.GetAddress(), nvn::CopyFlags(0));
        const nvn::CommandHandle handle = s_cmd.EndRecording();
        if (handle == 0) return FailCapture("cmd_rec");
        queue->SubmitCommands(1, &handle);
        // Finish (not fence+WaitSync): only this makes the GPU writes CPU-visible
        // on this driver. One-shot stall per screenshot -- acceptable.
        queue->Finish();

        bool untouched = true;
        for (size_t i = 0; i < kPoisonLen; ++i) {
            if (mapped[i] != PoisonByte(i)) { untouched = false; break; }
        }
        if (!untouched) { s_lastCopyLanded = true; break; }

        if (attempt == 0 && s_stagingFlags != kPoolReadbackFlags) {
            // GPU-cached staging pool swallowed the writes: rebuild it with
            // GPU_UNCACHED (copy-engine writes bypass the cache) and retry.
            DestroyStaging();
            s_stagingFlags = kPoolReadbackFlags;
            if (!EnsureStaging((size_t)w * h * 4)) return FailCapture("staging_rb_oom");
        }
    }
    if (!s_lastCopyLanded) return false;    // caller retries on a later present

    const uint8_t *pixels = mapped;

    // Short sequential name (00001.<ext>) -- the folder is dedicated to screenshots.
    std::string want = Config::screenshotFormat;
    for (char &c : want) c = (char)std::tolower((unsigned char)c);
    const bool pngWanted = (want == "png");
    const bool jpgWanted = (want == "jpg" || want == "jpeg");
    const char *ext = pngWanted ? "png" : (jpgWanted ? "jpg" : "bmp");
    char name[32];
    snprintf(name, sizeof(name), "%05u.%s", s_next, ext);

    bool ok;
    if (pngWanted)      ok = WritePng(pixels, w, h, srcIsBgra, name, sizeof(name));
    else if (jpgWanted) ok = WriteJpg(pixels, w, h, srcIsBgra, name, sizeof(name));
    else                ok = WriteBmp(pixels, w, h, srcIsBgra, name, sizeof(name));

    if (!ok) {
        return FailCapture(name);
    }

    ++s_next;
    SetToast("Screenshot saved: %s", name);
    return true;
}

void PollHotkey() {
    nn::hid::NpadHandheldState npad = nn::hid::GetMergedNpadState();

    const u64 now = (u64)nn::os::GetSystemTick().GetInt64Value();
    const u64 freq = (u64)nn::os::GetSystemTickFrequency();
    float dt = 1.0f / 60.0f;
    if (s_lastTick != 0 && freq > 0 && now > s_lastTick) {
        dt = (float)(now - s_lastTick) / (float)freq;
        if (dt <= 0.0f || dt > 0.5f) dt = 1.0f / 60.0f;
    }
    s_lastTick = now;

    // L3 + Plus, held 1.1s.
    const bool combo = (npad.buttons & nn::hid::Button::LStick) &&
                       (npad.buttons & nn::hid::Button::Plus);

    if (!combo) {
        s_hold  = 0.0f;
        s_armed = true;
        return;
    }
    if (!s_armed) return;

    s_hold += dt;
    if (s_hold >= 1.1f) {
        s_armed = false;
        Request();          // also plays the shutter sound
    }
}

} // namespace

// Runs inside nvnWindowAcquireTexture, on the game's graphics thread, after the
// image is handed over and before the engine can clear/render into it.
struct TexRec { NVNtexture *tex; int w, h, fmt; };
constexpr int kMaxTexRecs = 4096;   // long sessions create thousands of textures; the cap used to stop our lookup
static TexRec s_texRecs[kMaxTexRecs];
static int    s_texRecCount = 0;

static u32  s_loadingFrames = 0;
static u32  s_bgHandle = 0xFFFFFFFFu;
static bool s_aetDrawDumped = false;
using SetVisibleFn = void (*)(u32 handle, int visible);
static SetVisibleFn s_setVisible = nullptr;

void ClearAcquired(const nvn::Texture *tex) {
    if (tex == nullptr || s_dev == nullptr) return;
    auto *queue = reinterpret_cast<nvn::Queue *>(nvn_hooks::GetQueue());
    if (queue == nullptr) return;

    std::lock_guard<std::mutex> lock(s_gpuMutex);
    if (!EnsureCmd()) return;

    const nvn::Texture *colors[1] = { tex };
    const float magenta[4] = { 1.0f, 0.0f, 1.0f, 1.0f };

    s_cmd.AddCommandMemory(&s_cmdPool, 0, kCmdMemSize);
    s_cmd.AddControlMemory(s_ctrlStorage, kCtrlMemSize);
    s_cmd.BeginRecording();
    s_cmd.SetRenderTargets(1, colors, nullptr, nullptr, nullptr);
    s_cmd.ClearColor(0, magenta, nvn::ClearColorMask::RGBA);
    const nvn::CommandHandle h = s_cmd.EndRecording();
    if (h != 0) {
        queue->SubmitCommands(1, &h);
        queue->Finish();
    }
}

struct DrawRec { u32 kind, id; void *tex; int layer, prio, w, h; };
constexpr int kMaxDraws = 256;
static DrawRec s_draws[kMaxDraws];
static int     s_drawCount = 0;

void DumpDraws() {
    char path[192];
    snprintf(path, sizeof(path), "%s/drawlog.txt", s_dir);
    nn::fs::DeleteFile(path);
    if (R_FAILED(nn::fs::CreateFile(path, 0x8000))) return;
    nn::fs::FileHandle fh;
    if (R_FAILED(nn::fs::OpenFile(&fh, path, nn::fs::OpenMode_Write))) return;
    const auto opt = nn::fs::WriteOption::CreateOption(nn::fs::WriteOptionFlag_Flush);

    char line[160];
    int n = snprintf(line, sizeof(line), "count=%d\n", s_drawCount);
    u64 off = 0;
    nn::fs::WriteFile(fh, (s64)off, line, (u64)n, opt); off += (u64)n;
    for (int i = 0; i < s_drawCount; ++i) {
        const DrawRec &d = s_draws[i];
        n = snprintf(line, sizeof(line), "k=%u id=0x%x tex=0x%llx lay=%d pr=%d %dx%d\n",
                     d.kind, d.id, (unsigned long long)(uintptr_t)d.tex, d.layer, d.prio, d.w, d.h);
        nn::fs::WriteFile(fh, (s64)off, line, (u64)n, opt); off += (u64)n;
    }
    nn::fs::CloseFile(fh);
}

void ScanForTex(char *buf, int &n, int cap, const char *tag, const uint8_t *rbase, int len,
                int depth) {
    if (rbase == nullptr) return;
    for (int off = 0; off < len && n < cap - 96; off += 8) {
        const uintptr_t w = *reinterpret_cast<const uintptr_t *>(rbase + off);
        if (w < 0x100000000ull || (w & 7) != 0) continue;
        {
            std::lock_guard<std::mutex> lock(s_texMutex);
            for (int i = 0; i < s_texRecCount && n < cap - 96; ++i) {
                if (reinterpret_cast<uintptr_t>(s_texRecs[i].tex) == w) {
                    n += snprintf(buf + n, cap - n, "NVNTEX %s+0x%x -> %dx%d\n",
                                  tag, off, s_texRecs[i].w, s_texRecs[i].h);
                }
            }
        }
        void *res = *reinterpret_cast<void **>(w + 0x28);
        if (res != nullptr) {
            const int rw = *reinterpret_cast<int *>((uintptr_t)res + 0x26C);
            const int rh = *reinterpret_cast<int *>((uintptr_t)res + 0x278);
            if (rw >= 1900 && rw <= 4096 && rh >= 1000 && rh <= 4096) {
                n += snprintf(buf + n, cap - n, "TEXOBJ %s+0x%x ptr=0x%llx res=%dx%d\n",
                              tag, off, (unsigned long long)w, rw, rh);
                if (depth > 0) {
                    char sub[28];
                    snprintf(sub, sizeof(sub), "%s>", tag);
                    ScanForTex(buf, n, cap, sub, reinterpret_cast<const uint8_t *>(w), 0x100, depth - 1);
                }
            }
        }
    }
}

void DumpAet(const void *args, void *const *tmp) {
    char path[192];
    snprintf(path, sizeof(path), "%s/aetlog.txt", s_dir);
    nn::fs::DeleteFile(path);
    if (R_FAILED(nn::fs::CreateFile(path, 0x10000))) return;
    nn::fs::FileHandle fh;
    if (R_FAILED(nn::fs::OpenFile(&fh, path, nn::fs::OpenMode_Write))) return;
    const auto opt = nn::fs::WriteOption::CreateOption(nn::fs::WriteOptionFlag_Flush);

    char buf[8192];
    int n = 0;
    n += snprintf(buf + n, sizeof(buf) - n, "args=%llx tmp=%llx\n",
                  (unsigned long long)(uintptr_t)args, (unsigned long long)(uintptr_t)tmp);

    const char *name = (args != nullptr) ? *reinterpret_cast<const char *const *>((uintptr_t)args + 8)
                                         : nullptr;
    n += snprintf(buf + n, sizeof(buf) - n, "name=%s\n", name ? name : "(null)");

    for (int i = 0; i < 3; ++i)
        n += snprintf(buf + n, sizeof(buf) - n, "tmp[%d]=0x%llx\n", i,
                      (unsigned long long)(uintptr_t)tmp[i]);

    if (tmp[0] != nullptr) {
        n += snprintf(buf + n, sizeof(buf) - n, "vtable:");
        for (int i = 0; i < 24 && n < (int)sizeof(buf) - 16; ++i)
            n += snprintf(buf + n, sizeof(buf) - n, " %llx",
                          (unsigned long long)(uintptr_t)reinterpret_cast<void **>(tmp[0])[i]);
        n += snprintf(buf + n, sizeof(buf) - n, "\n");
    }
    auto hex = [&](const char *tag, const void *p, int len) {
        if (p == nullptr) return;
        n += snprintf(buf + n, sizeof(buf) - n, "%s @%llx:", tag, (unsigned long long)(uintptr_t)p);
        for (int i = 0; i < len && n < (int)sizeof(buf) - 4; ++i)
            n += snprintf(buf + n, sizeof(buf) - n, " %02x", reinterpret_cast<const uint8_t *>(p)[i]);
        n += snprintf(buf + n, sizeof(buf) - n, "\n");
    };
    hex("entry", tmp[1], 0x120);
    hex("object", tmp[2], 0x300);
    hex("args_raw", args, 0x140);

    const uintptr_t base = exl::util::GetMainModuleInfo().m_Total.m_Start;
    n += snprintf(buf + n, sizeof(buf) - n, "base=0x%llx scene=%u\n",
                  (unsigned long long)base,
                  args ? (*reinterpret_cast<const u32 *>(args) >> 16) : 0u);
    if (tmp[0] != nullptr) {
        n += snprintf(buf + n, sizeof(buf) - n, "vtaboff:");
        for (int i = 0; i < 40 && n < (int)sizeof(buf) - 24; ++i) {
            const uintptr_t p = reinterpret_cast<const uintptr_t *>(tmp[0])[i];
            n += snprintf(buf + n, sizeof(buf) - n, " %llx", (unsigned long long)(p - base));
        }
        n += snprintf(buf + n, sizeof(buf) - n, "\n");
    }

    ScanForTex(buf, n, sizeof(buf), "entry", reinterpret_cast<const uint8_t *>(tmp[1]), 0x120, 1);
    ScanForTex(buf, n, sizeof(buf), "object", reinterpret_cast<const uint8_t *>(tmp[2]), 0x300, 1);
    if (tmp[1] != nullptr) {
        const int cnt = *reinterpret_cast<const int *>(reinterpret_cast<uintptr_t>(tmp[1]) + 0x28);
        const void *parts = *reinterpret_cast<void **>(reinterpret_cast<uintptr_t>(tmp[1]) + 0x30);
        if (parts != nullptr && cnt > 0 && cnt < 256) {
            n += snprintf(buf + n, sizeof(buf) - n, "parts=%llx n=%d\n",
                          (unsigned long long)(uintptr_t)parts, cnt);
            ScanForTex(buf, n, sizeof(buf), "parts", reinterpret_cast<const uint8_t *>(parts),
                       cnt * 0x10, 1);
        }
    }

    nn::fs::WriteFile(fh, 0, buf, (u64)n, opt);
    nn::fs::CloseFile(fh);
}

static u32 s_aetFileCount = 0;
HOOK_DEFINE_TRAMPOLINE(AetFileProbeHook) {
    static void *Callback(u64 mgr, u64 id, u64 name, u64 out) {
        int texStart = 0;
        { std::lock_guard<std::mutex> lock(s_texMutex); texStart = s_texRecCount; }
        void *r = Orig(mgr, id, name, out);
        TexRec snap[64];
        int added = 0;
        {
            std::lock_guard<std::mutex> lock(s_texMutex);
            if (s_texRecCount > texStart) {
                added = s_texRecCount - texStart;
                if (added > 64) added = 64;
                for (int i = 0; i < added; ++i) snap[i] = s_texRecs[texStart + i];
            }
        }
        if (added > 0) {
            char path[192];
            snprintf(path, sizeof(path), "%s/aetfiles.txt", s_dir);
            nn::fs::FileHandle fh;
            const bool exists = R_SUCCEEDED(nn::fs::OpenFile(&fh, path, nn::fs::OpenMode_ReadWrite));
            if (exists) {
                long sz = 0;
                nn::fs::GetFileSize(&sz, fh);
                char hdr[64];
                int hn = snprintf(hdr, sizeof(hdr), "aetfile #%u id=%u tex+%d\n",
                                  s_aetFileCount++, (unsigned)id, added);
                const auto opt = nn::fs::WriteOption::CreateOption(nn::fs::WriteOptionFlag_Flush);
                nn::fs::WriteFile(fh, sz, hdr, (u64)hn, opt);
                long off = sz + hn;
                char line[128];
                for (int i = 0; i < added; ++i) {
                    int n = snprintf(line, sizeof(line), "  0x%llx %dx%d fmt=%d\n",
                                     (unsigned long long)(uintptr_t)snap[i].tex,
                                     snap[i].w, snap[i].h, snap[i].fmt);
                    nn::fs::WriteFile(fh, off, line, (u64)n, opt); off += n;
                }
                nn::fs::CloseFile(fh);
            } else if (R_SUCCEEDED(nn::fs::CreateFile(path, 0x8000)) &&
                       R_SUCCEEDED(nn::fs::OpenFile(&fh, path, nn::fs::OpenMode_Write))) {
                const auto opt = nn::fs::WriteOption::CreateOption(nn::fs::WriteOptionFlag_Flush);
                char hdr[64];
                int hn = snprintf(hdr, sizeof(hdr), "aetfile #%u id=%u tex+%d\n",
                                  s_aetFileCount++, (unsigned)id, added);
                nn::fs::WriteFile(fh, 0, hdr, (u64)hn, opt);
                long off = hn;
                char line[128];
                for (int i = 0; i < added; ++i) {
                    int n = snprintf(line, sizeof(line), "  0x%llx %dx%d fmt=%d\n",
                                     (unsigned long long)(uintptr_t)snap[i].tex,
                                     snap[i].w, snap[i].h, snap[i].fmt);
                    nn::fs::WriteFile(fh, off, line, (u64)n, opt); off += n;
                }
                nn::fs::CloseFile(fh);
            }
        }
        return r;
    }
};

HOOK_DEFINE_TRAMPOLINE(AetDrawProbeHook) {
    static void Callback(void *self, void *mtx, void *extra) {
        if (s_loadingFrames > 0 && !s_aetDrawDumped && self != nullptr) {
            s_aetDrawDumped = true;
            char path[192];
            snprintf(path, sizeof(path), "%s/aetdraw.txt", s_dir);
            nn::fs::DeleteFile(path);
            if (R_SUCCEEDED(nn::fs::CreateFile(path, 0x8000))) {
                nn::fs::FileHandle fh;
                if (R_SUCCEEDED(nn::fs::OpenFile(&fh, path, nn::fs::OpenMode_Write))) {
                    const auto opt = nn::fs::WriteOption::CreateOption(nn::fs::WriteOptionFlag_Flush);
                    char buf[8192];
                    int n = 0;
                    const uintptr_t base = exl::util::GetMainModuleInfo().m_Total.m_Start;
                    void *entry = *reinterpret_cast<void **>(reinterpret_cast<uintptr_t>(self) + 8);
                    n += snprintf(buf + n, sizeof(buf) - n,
                                  "self=%llx entry=%llx mtx=%llx extra=%llx base=0x%llx\n",
                                  (unsigned long long)(uintptr_t)self,
                                  (unsigned long long)(uintptr_t)entry,
                                  (unsigned long long)(uintptr_t)mtx,
                                  (unsigned long long)(uintptr_t)extra,
                                  (unsigned long long)base);
                    n += snprintf(buf + n, sizeof(buf) - n, "vtable:");
                    for (int i = 0; i < 40 && n < (int)sizeof(buf) - 24; ++i) {
                        const uintptr_t p = reinterpret_cast<const uintptr_t *>(self)[i];
                        n += snprintf(buf + n, sizeof(buf) - n, " %llx",
                                      (unsigned long long)(p - base));
                    }
                    n += snprintf(buf + n, sizeof(buf) - n, "\n");

                    const uint8_t *ptrs[2] = { reinterpret_cast<const uint8_t *>(self),
                                               reinterpret_cast<const uint8_t *>(entry) };
                    const char *tags[2] = { "self", "entry" };
                    for (int k = 0; k < 2; ++k) {
                        if (ptrs[k] == nullptr) continue;
                        n += snprintf(buf + n, sizeof(buf) - n, "%s @%llx:", tags[k],
                                      (unsigned long long)(uintptr_t)ptrs[k]);
                        for (int i = 0; i < 0x200 && n < (int)sizeof(buf) - 4; ++i)
                            n += snprintf(buf + n, sizeof(buf) - n, " %02x", ptrs[k][i]);
                        n += snprintf(buf + n, sizeof(buf) - n, "\n");
                        ScanForTex(buf, n, sizeof(buf), tags[k], ptrs[k], 0x200, 2);
                    }
                    nn::fs::WriteFile(fh, 0, buf, (u64)n, opt);
                    nn::fs::CloseFile(fh);
                }
            }
        }
        Orig(self, mtx, extra);
    }
};

HOOK_DEFINE_TRAMPOLINE(AetLayerProbeHook) {
    static u64 Callback(u64 manager, void *tmp, void *args) {
        const char *name = (args != nullptr)
                               ? *reinterpret_cast<const char *const *>((uintptr_t)args + 8)
                               : nullptr;
        bool want = false;
        if (name != nullptr) {
            want = (strcmp(name, "bg_ft") == 0 || strcmp(name, "bg_f") == 0 ||
                    strcmp(name, "bg_t") == 0 || strcmp(name, "loading_bg") == 0);
        }
        u64 r = Orig(manager, tmp, args);
        if (want && tmp != nullptr) DumpAet(args, reinterpret_cast<void *const *>(tmp));
        return r;
    }
};

void OnAcquire(NVNwindow *window, int textureIndex, const nvn::Texture *texture) {
    (void)window;
    (void)textureIndex;
    ++s_acqCount;

    if (s_loadingFrames > 0 && texture != nullptr) {
        if (s_setVisible != nullptr && s_bgHandle != 0xFFFFFFFFu) {
            s_setVisible(s_bgHandle, 0);
        }
        if (s_dev == nullptr) {
            s_dev = reinterpret_cast<nvn::Device *>(nvn_hooks::GetDevice());
            if (s_dev != nullptr) nvn_hooks::LoadCppProcsOnce();
        }
        ClearAcquired(texture);
    }
}

using TexGetIntFn = int (*)(const NVNtexture *);
using TexGetFmtFn = NVNformat (*)(const NVNtexture *);
static TexGetIntFn s_texW = nullptr;
static TexGetIntFn s_texH = nullptr;
static TexGetFmtFn s_texFmt = nullptr;

void EnsureTexProcs() {
    if (s_texW != nullptr) return;
    auto gp  = nvn_hooks::GetDeviceGetProcAddress();
    auto dev = nvn_hooks::GetDevice();
    if (gp == nullptr || dev == nullptr) return;
    const NVNdevice *d = reinterpret_cast<const NVNdevice *>(dev);
    s_texW   = reinterpret_cast<TexGetIntFn>(gp(d, "nvnTextureGetWidth"));
    s_texH   = reinterpret_cast<TexGetIntFn>(gp(d, "nvnTextureGetHeight"));
    s_texFmt = reinterpret_cast<TexGetFmtFn>(gp(d, "nvnTextureGetFormat"));
}

// Set while we are inside our own s_texCreate() call: the engine initialises the
// NVN texture synchronously there, so this captures the exact object for the
// background instead of guessing by size afterwards.
static std::atomic<bool>                s_captureBgTex{false};
static std::atomic<const nvn::Texture *> s_capturedBgTex{nullptr};

void OnTextureInit(NVNtexture *tex) {
    if (s_captureBgTex.load(std::memory_order_acquire))
        s_capturedBgTex.store(reinterpret_cast<const nvn::Texture *>(tex), std::memory_order_release);
    EnsureTexProcs();
    if (s_texW == nullptr || s_texH == nullptr || tex == nullptr) return;

    const int w = s_texW(tex);
    const int h = s_texH(tex);
    if (w < 512 || h < 512) return;

    const int fmt = (s_texFmt != nullptr) ? (int)s_texFmt(tex) : -1;
    std::lock_guard<std::mutex> lock(s_texMutex);
    for (int i = 0; i < s_texRecCount; ++i) if (s_texRecs[i].tex == tex) return;
    if (s_texRecCount >= kMaxTexRecs) {
        const int keep = kMaxTexRecs / 2;
        memmove(&s_texRecs[0], &s_texRecs[kMaxTexRecs - keep], sizeof(TexRec) * keep);
        s_texRecCount = keep;
    }

    TexRec &r = s_texRecs[s_texRecCount++];
    r.tex = tex; r.w = w; r.h = h; r.fmt = fmt;
}

void DecodeDXT5Block(const uint8_t *src, uint8_t out[16][4]) {
    const uint8_t a0 = src[0], a1 = src[1];
    uint8_t at[8];
    at[0] = a0; at[1] = a1;
    if (a0 > a1) for (int i = 0; i < 6; ++i) at[2 + i] = (uint8_t)(((6 - i) * a0 + (1 + i) * a1) / 7);
    else { for (int i = 0; i < 4; ++i) at[2 + i] = (uint8_t)(((4 - i) * a0 + (1 + i) * a1) / 5);
           at[6] = 0; at[7] = 255; }
    uint64_t abits = 0;
    for (int i = 0; i < 6; ++i) abits |= (uint64_t)src[2 + i] << (8 * i);
    const uint16_t c0 = (uint16_t)(src[8] | (src[9] << 8));
    const uint16_t c1 = (uint16_t)(src[10] | (src[11] << 8));
    uint32_t cbits = 0;
    for (int i = 0; i < 4; ++i) cbits |= (uint32_t)src[12 + i] << (8 * i);
    uint8_t cr[4], cg[4], cb[4];
    cr[0] = (uint8_t)((c0 >> 11) & 0x1F); cg[0] = (uint8_t)((c0 >> 5) & 0x3F); cb[0] = (uint8_t)(c0 & 0x1F);
    cr[1] = (uint8_t)((c1 >> 11) & 0x1F); cg[1] = (uint8_t)((c1 >> 5) & 0x3F); cb[1] = (uint8_t)(c1 & 0x1F);
    cr[2] = (uint8_t)((2 * cr[0] + cr[1]) / 3); cg[2] = (uint8_t)((2 * cg[0] + cg[1]) / 3);
    cb[2] = (uint8_t)((2 * cb[0] + cb[1]) / 3);
    cr[3] = (uint8_t)((cr[0] + 2 * cr[1]) / 3); cg[3] = (uint8_t)((cg[0] + 2 * cg[1]) / 3);
    cb[3] = (uint8_t)((cb[0] + 2 * cb[1]) / 3);
    if (c0 <= c1) {
        cr[2] = (uint8_t)((cr[0] + cr[1]) / 2); cg[2] = (uint8_t)((cg[0] + cg[1]) / 2);
        cb[2] = (uint8_t)((cb[0] + cb[1]) / 2);
        cr[3] = 0; cg[3] = 0; cb[3] = 0;
    }
    for (int p = 0; p < 16; ++p) {
        const int ai = (int)((abits >> (3 * p)) & 7);
        const int ci = (int)((cbits >> (2 * p)) & 3);
        out[p][0] = (uint8_t)((cr[ci] << 3) | (cr[ci] >> 2));
        out[p][1] = (uint8_t)((cg[ci] << 2) | (cg[ci] >> 4));
        out[p][2] = (uint8_t)((cb[ci] << 3) | (cb[ci] >> 2));
        out[p][3] = at[ai];
    }
}

void WriteAtlasBmp(const uint8_t *dxt, int w, int h, const char *name) {
    const int rowBytes = w * 3;
    const int pad      = (4 - (rowBytes & 3)) & 3;
    const int fileRow  = rowBytes + pad;
    const uint32_t imgSize  = (uint32_t)fileRow * (uint32_t)h;
    const uint32_t fileSize = 54u + imgSize;

    char path[192];
    snprintf(path, sizeof(path), "%s/%s", s_dir, name);
    nn::fs::DeleteFile(path);
    if (R_FAILED(nn::fs::CreateFile(path, (s64)fileSize))) return;
    nn::fs::FileHandle fh;
    if (R_FAILED(nn::fs::OpenFile(&fh, path, nn::fs::OpenMode_Write))) return;
    const auto opt = nn::fs::WriteOption::CreateOption(nn::fs::WriteOptionFlag_Flush);

    uint8_t hdr[54];
    memset(hdr, 0, sizeof(hdr));
    hdr[0] = 'B'; hdr[1] = 'M';
    *(uint32_t *)(hdr + 2)  = fileSize;
    *(uint32_t *)(hdr + 10) = 54;
    *(uint32_t *)(hdr + 14) = 40;
    *(int32_t  *)(hdr + 18) = w;
    *(int32_t  *)(hdr + 22) = h;
    *(uint16_t *)(hdr + 26) = 1;
    *(uint16_t *)(hdr + 28) = 24;
    *(uint32_t *)(hdr + 34) = imgSize;
    nn::fs::WriteFile(fh, 0, hdr, 54, opt);

    uint8_t *lines  = (uint8_t *)malloc((size_t)w * 4 * 4);
    uint8_t *outRow = (uint8_t *)malloc((size_t)fileRow);
    if (lines == nullptr || outRow == nullptr) { free(lines); free(outRow); nn::fs::CloseFile(fh); return; }

    const int bpr = w / 4;
    for (int by = 0; by < h / 4; ++by) {
        for (int bx = 0; bx < bpr; ++bx) {
            uint8_t px[16][4];
            DecodeDXT5Block(dxt + ((size_t)by * bpr + bx) * 16, px);
            for (int r = 0; r < 4; ++r)
                memcpy(lines + ((size_t)r * w + bx * 4) * 4, px[r * 4], 16);
        }
        for (int rr = 0; rr < 4; ++rr) {
            const int bmpRow = h - 1 - (by * 4 + rr);
            const uint8_t *s = lines + (size_t)rr * w * 4;
            uint8_t *o = outRow;
            for (int x = 0; x < w; ++x) { o[0] = s[2]; o[1] = s[1]; o[2] = s[0]; s += 4; o += 3; }
            if (pad) memset(o, 0, pad);
            nn::fs::WriteFile(fh, (s64)(54u + (u64)bmpRow * (u64)fileRow), outRow, (u64)fileRow, opt);
        }
    }
    free(lines); free(outRow);
    nn::fs::CloseFile(fh);
}

void DumpBigTextures() {
    if (s_dev == nullptr) return;
    auto *queue = reinterpret_cast<nvn::Queue *>(nvn_hooks::GetQueue());
    if (queue == nullptr) return;

    TexRec cand[8];
    int candCount = 0;
    {
        std::lock_guard<std::mutex> lock(s_texMutex);
        for (int i = 0; i < s_texRecCount && candCount < 8; ++i) {
            if (s_texRecs[i].w >= 2048 && s_texRecs[i].h >= 2048 && s_texRecs[i].fmt == 68)
                cand[candCount++] = s_texRecs[i];
        }
    }

    std::lock_guard<std::mutex> glock(s_gpuMutex);
    if (!EnsureCmd()) return;

    for (int i = 0; i < candCount; ++i) {
        const TexRec &r = cand[i];
        const size_t blocks = (size_t)(r.w / 4) * (size_t)(r.h / 4);
        if (!EnsureStaging(blocks * 16)) continue;

        nvn::CopyRegion region = { 0, 0, 0, r.w, r.h, 1 };
        s_cmd.AddCommandMemory(&s_cmdPool, 0, kCmdMemSize);
        s_cmd.AddControlMemory(s_ctrlStorage, kCtrlMemSize);
        s_cmd.BeginRecording();
        s_cmd.SetCopyRowStride(0);
        s_cmd.CopyTextureToBuffer(reinterpret_cast<const nvn::Texture *>(r.tex), nullptr, &region,
                                  s_buf.GetAddress(), nvn::CopyFlags(0));
        const nvn::CommandHandle h = s_cmd.EndRecording();
        if (h == 0) continue;
        queue->SubmitCommands(1, &h);
        queue->Finish();

        const uint8_t *src = reinterpret_cast<const uint8_t *>(s_buf.Map());
        if (src == nullptr) continue;

        char name[32];
        snprintf(name, sizeof(name), "atlas_%d_%dx%d.bmp", i, r.w, r.h);
        WriteAtlasBmp(src, r.w, r.h, name);
    }
}

struct RegRec { u32 pool; int index; const nvn::Texture *tex; };
struct BindRec { u32 pool; unsigned long long handle; };
constexpr int kMaxRegs = 4096;
constexpr int kMaxBinds = 512;
static RegRec s_regs[kMaxRegs];
static int    s_regCount = 0;
static BindRec s_binds[kMaxBinds];
static int     s_bindCount = 0;

void OnRegTex(NVNtexturePool *pool, int index, const NVNtexture *tex) {
    if (s_regCount >= kMaxRegs) return;
    s_regs[s_regCount].pool  = (u32)(uintptr_t)pool;
    s_regs[s_regCount].index = index;
    s_regs[s_regCount].tex   = reinterpret_cast<const nvn::Texture *>(tex);
    ++s_regCount;
}
void OnSetPool(NVNtexturePool *) {}
void OnBindTex(NVNtexturePool *pool, unsigned long long handle) {
    if (s_loadingFrames == 0 || s_bindCount >= kMaxBinds) return;
    s_binds[s_bindCount].pool   = (u32)(uintptr_t)pool;
    s_binds[s_bindCount].handle = handle;
    ++s_bindCount;
}

void DumpBoundTextures() {
    if (s_dev == nullptr) return;
    auto *queue = reinterpret_cast<nvn::Queue *>(nvn_hooks::GetQueue());
    if (queue == nullptr) return;
    EnsureTexProcs();
    if (s_texW == nullptr) return;

    const nvn::Texture *uniq[24];
    int uniqCount = 0;
    for (int i = 0; i < s_bindCount && uniqCount < 24; ++i) {
        const BindRec &b = s_binds[i];
        const nvn::Texture *hit = nullptr;
        for (int k = 0; k < s_regCount; ++k) {
            if (s_regs[k].pool != b.pool) continue;
            const unsigned long long idx = b.handle & 0xFFFFull;
            if ((unsigned long long)(unsigned)s_regs[k].index == idx) { hit = s_regs[k].tex; break; }
        }
        if (hit == nullptr) continue;
        bool seen = false;
        for (int u = 0; u < uniqCount; ++u) if (uniq[u] == hit) { seen = true; break; }
        if (!seen) uniq[uniqCount++] = hit;
    }

    std::lock_guard<std::mutex> glock(s_gpuMutex);
    if (!EnsureCmd()) return;

    int dumped = 0;
    for (int u = 0; u < uniqCount && dumped < 12; ++u) {
        const NVNtexture *raw = reinterpret_cast<const NVNtexture *>(uniq[u]);
        const int w = s_texW(raw), h = s_texH(raw);
        const int fmt = (s_texFmt != nullptr) ? (int)s_texFmt(raw) : -1;
        if (w < 512 || h < 512 || fmt != 68) continue;
        if (!EnsureStaging((size_t)(w / 4) * (h / 4) * 16)) continue;

        nvn::CopyRegion region = { 0, 0, 0, w, h, 1 };
        s_cmd.AddCommandMemory(&s_cmdPool, 0, kCmdMemSize);
        s_cmd.AddControlMemory(s_ctrlStorage, kCtrlMemSize);
        s_cmd.BeginRecording();
        s_cmd.SetCopyRowStride(0);
        s_cmd.CopyTextureToBuffer(uniq[u], nullptr, &region, s_buf.GetAddress(), nvn::CopyFlags(0));
        const nvn::CommandHandle hh = s_cmd.EndRecording();
        if (hh == 0) continue;
        queue->SubmitCommands(1, &hh);
        queue->Finish();
        const uint8_t *src = reinterpret_cast<const uint8_t *>(s_buf.Map());
        if (src == nullptr) continue;
        char name[48];
        snprintf(name, sizeof(name), "bound_%d_%dx%d_fmt%d.bmp", dumped, w, h, fmt);
        WriteAtlasBmp(src, w, h, name);
        ++dumped;
    }
}

void DumpBinds() {
    EnsureTexProcs();
    char path[192];
    snprintf(path, sizeof(path), "%s/texbind.txt", s_dir);
    nn::fs::DeleteFile(path);
    if (R_FAILED(nn::fs::CreateFile(path, 0x10000))) return;
    nn::fs::FileHandle fh;
    if (R_FAILED(nn::fs::OpenFile(&fh, path, nn::fs::OpenMode_Write))) return;
    const auto opt = nn::fs::WriteOption::CreateOption(nn::fs::WriteOptionFlag_Flush);
    char line[192];
    u64 off = 0;
    int n = snprintf(line, sizeof(line), "regs=%d binds=%d\n", s_regCount, s_bindCount);
    nn::fs::WriteFile(fh, (s64)off, line, (u64)n, opt); off += (u64)n;

    for (int i = 0; i < s_bindCount && i < 200; ++i) {
        const BindRec &b = s_binds[i];
        const nvn::Texture *hit = nullptr;
        int hitIdx = -1;
        for (int k = 0; k < s_regCount; ++k) {
            if (s_regs[k].pool != b.pool) continue;
            const unsigned long long idx = b.handle & 0xFFFFull;
            if ((unsigned long long)(unsigned)s_regs[k].index == idx ||
                (unsigned long long)(unsigned)s_regs[k].index == (b.handle & 0xFFFFFull)) {
                hit = s_regs[k].tex; hitIdx = s_regs[k].index; break;
            }
        }
        int w = 0, h = 0, fmt = -1;
        if (hit != nullptr && s_texW != nullptr) {
            w = s_texW(reinterpret_cast<const NVNtexture *>(hit));
            h = s_texH(reinterpret_cast<const NVNtexture *>(hit));
            if (s_texFmt) fmt = (int)s_texFmt(reinterpret_cast<const NVNtexture *>(hit));
        }
        n = snprintf(line, sizeof(line), "bind pool=0x%x h=0x%llx idx=%d tex=0x%llx %dx%d fmt=%d\n",
                     b.pool, b.handle, hitIdx, (unsigned long long)(uintptr_t)hit, w, h, fmt);
        nn::fs::WriteFile(fh, (s64)off, line, (u64)n, opt); off += (u64)n;
    }
    nn::fs::CloseFile(fh);
}

void DumpTextures() {
    char path[192];
    snprintf(path, sizeof(path), "%s/texlog.txt", s_dir);
    nn::fs::DeleteFile(path);
    if (R_FAILED(nn::fs::CreateFile(path, 0x10000))) return;

    nn::fs::FileHandle fh;
    if (R_FAILED(nn::fs::OpenFile(&fh, path, nn::fs::OpenMode_Write))) return;
    const auto opt = nn::fs::WriteOption::CreateOption(nn::fs::WriteOptionFlag_Flush);

    char line[128];
    u64 off = 0;
    std::lock_guard<std::mutex> lock(s_texMutex);
    int n = snprintf(line, sizeof(line), "count=%d\n", s_texRecCount);
    nn::fs::WriteFile(fh, (s64)off, line, (u64)n, opt); off += (u64)n;
    for (int i = 0; i < s_texRecCount; ++i) {
        n = snprintf(line, sizeof(line), "0x%llx %dx%d fmt=%d\n",
                     (unsigned long long)(uintptr_t)s_texRecs[i].tex,
                     s_texRecs[i].w, s_texRecs[i].h, s_texRecs[i].fmt);
        nn::fs::WriteFile(fh, (s64)off, line, (u64)n, opt); off += (u64)n;
    }
    nn::fs::CloseFile(fh);
}

HOOK_DEFINE_TRAMPOLINE(SprDrawImplProbeHook) {
    static void *Callback(void *manager, void *args) {
        void *ret = Orig(manager, args);
        if (s_loadingFrames > 0 && s_drawCount < kMaxDraws && args != nullptr) {
            const u32 *a = reinterpret_cast<const u32 *>(args);
            DrawRec &d = s_draws[s_drawCount];
            d.kind = a[0]; d.id = a[1]; d.layer = (int)a[6]; d.prio = (int)a[7];
            d.tex = (ret != nullptr) ? reinterpret_cast<void **>(ret)[0x14] : nullptr;
            d.w = d.h = 0;
            if (d.tex != nullptr) {
                void *res = *reinterpret_cast<void **>((uintptr_t)d.tex + 0x28);
                if (res != nullptr) {
                    d.w = *reinterpret_cast<int *>((uintptr_t)res + 0x26C);
                    d.h = *reinterpret_cast<int *>((uintptr_t)res + 0x278);
                }
            }
            ++s_drawCount;
        }
        return ret;
    }
};

HOOK_DEFINE_TRAMPOLINE(LoadingBgProbeHook) {
    static void Callback(u64 self) {
        Orig(self);
        s_loadingFrames = 600;
        s_drawCount = 0;
        s_bgHandle = *reinterpret_cast<u32 *>(self + 0x78);
        s_aetDrawDumped = false;
        if (s_setVisible == nullptr) {
            s_setVisible = reinterpret_cast<SetVisibleFn>(
                exl::util::GetMainModuleInfo().m_Total.m_Start + 0x21FB40);
        }
        DumpTextures();
        DumpBigTextures();
    }
};

using DefaultSprArgsFn = void (*)(void *);
using DrawSprFn        = void *(*)(void *);
using TexIdAllocFn     = unsigned (*)(unsigned);
using TexDepthFn = void *(*)(unsigned, int, int, int, int, int,
                             const void *, int, int, int, int, int, int);
using TexCreateFn  = void *(*)(unsigned, int, int, int, int);
using TexReleaseFn = void (*)(void *);
using GfxAssignFn  = void (*)(void *, void *);

using GetFtThemeFn = void *(*)(void);
static GetFtThemeFn s_getFtTheme = nullptr;

static void LoadScreensMirror(u64 self, bool seed) {
    if (s_getFtTheme == nullptr || self == 0) return;
    void *p = s_getFtTheme();
    if (p == nullptr) return;
    u32 *slot = reinterpret_cast<u32 *>((char *)p + 4);
    u32 *row  = reinterpret_cast<u32 *>(uintptr_t(self) + 0x198);
    if (seed) { *row = *slot; }
    else      { *slot = *row; }
}

static u32 LoadScreensMode() {
    if (s_getFtTheme == nullptr) return 2;
    void *p = s_getFtTheme();
    if (p == nullptr) return 2;
    return *reinterpret_cast<u32 *>((char *)p + 4);
}

HOOK_DEFINE_TRAMPOLINE(LoadScreensCommitHook) {
    static u64 Callback(u64 self, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 a6, u64 a7) {
        u64 r = Orig(self, a1, a2, a3, a4, a5, a6, a7);
        LoadScreensMirror(self, false);
        return r;
    }
};

HOOK_DEFINE_TRAMPOLINE(LoadScreensSeedHook) {
    static u64 Callback(u64 self, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 a6, u64 a7) {
        u64 r = Orig(self, a1, a2, a3, a4, a5, a6, a7);
        LoadScreensMirror(self, true);
        return r;
    }
};

static DefaultSprArgsFn s_defSpr     = nullptr;
static DrawSprFn        s_drawSpr    = nullptr;
static TexIdAllocFn     s_texIdAlloc = nullptr;
static TexDepthFn       s_texDepth   = nullptr;
static TexCreateFn      s_texCreate  = nullptr;
static TexReleaseFn     s_texRelease = nullptr;
static GfxAssignFn      s_gfxAssign  = nullptr;

static constexpr int kBgW = 1920, kBgH = 1080;  // matches the BG sprite size (7.9 MB staging)
static constexpr bool kProbeSwapTexture = true;
static void  *s_bgRec      = nullptr;
static const nvn::Texture *s_bgTex = nullptr;   // kept alive between loads
static void  *s_bgKeys[4]  = { nullptr, nullptr, nullptr, nullptr };
static unsigned s_bgIds[4] = { 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu };
static int    s_bgKeyCount = 0;
static void  *s_bgPending  = nullptr;
static u64    s_bgStartTick = 0;
static std::atomic<bool> s_bgActive{false};
static std::atomic<bool> s_bgLogged{false};
static const u32 *s_bgHandlePtr = nullptr;

static void SprSetU(void *p, int off, unsigned v) { *reinterpret_cast<unsigned *>((char *)p + off) = v; }
static void SprSetF(void *p, int off, float v)    { *reinterpret_cast<float *>((char *)p + off) = v; }

// Caller must hold s_gpuMutex.
static bool UploadStagingTexLocked(const nvn::Texture *tex, int w, int h) {
    auto *queue = reinterpret_cast<nvn::Queue *>(nvn_hooks::GetQueue());
    if (queue == nullptr || !EnsureCmd()) return false;
    s_cmd.AddCommandMemory(&s_cmdPool, 0, kCmdMemSize);
    s_cmd.AddControlMemory(s_ctrlStorage, kCtrlMemSize);
    s_cmd.BeginRecording();
    nvn::CopyRegion region = { 0, 0, 0, w, h, 1 };
    s_cmd.SetCopyRowStride(w * 4);
    s_cmd.CopyBufferToTexture(s_buf.GetAddress(), tex, nullptr, &region, nvn::CopyFlags(0));
    const nvn::CommandHandle hh = s_cmd.EndRecording();
    if (hh == 0) return false;
    queue->SubmitCommands(1, &hh);
    queue->Finish();
    return true;
}

// Caller must hold s_gpuMutex.
static bool UploadBmpToTextureLocked(const nvn::Texture *tex, const char *path, int w, int h) {
    if (tex == nullptr || w <= 0 || h <= 0) return false;
    nn::fs::FileHandle fh;
    if (R_FAILED(nn::fs::OpenFile(&fh, path, nn::fs::OpenMode_Read))) return false;
    unsigned char hdr[54];
    if (R_FAILED(nn::fs::ReadFile(fh, 0, hdr, 54))) { nn::fs::CloseFile(fh); return false; }
    const int sw = *reinterpret_cast<int *>(hdr + 18);
    const int rawH = *reinterpret_cast<int *>(hdr + 22);
    const int bpp = *reinterpret_cast<unsigned short *>(hdr + 28);
    const unsigned dataOff = *reinterpret_cast<unsigned *>(hdr + 10);
    if (sw <= 0 || rawH == 0 || bpp != 24 || sw > 16384) { nn::fs::CloseFile(fh); return false; }
    const bool topDown = rawH < 0;
    const int sh = topDown ? -rawH : rawH;
    const int srcRow = (sw * 3 + 3) & ~3;
    const size_t need = (size_t)w * h * 4;
    if (!EnsureStaging(need)) { nn::fs::CloseFile(fh); return false; }
    unsigned char *dst = reinterpret_cast<unsigned char *>(s_buf.Map());
    unsigned char *row = reinterpret_cast<unsigned char *>(malloc((size_t)srcRow));
    if (dst == nullptr || row == nullptr) { free(row); nn::fs::CloseFile(fh); return false; }
    bool ok = true;
    for (int y = 0; y < h && ok; ++y) {
        const int sy = h - 1 - y;
        const int ty = (int)((long)sy * sh / h);
        const int fileRow = topDown ? ty : (sh - 1 - ty);
        if (R_FAILED(nn::fs::ReadFile(fh, (s64)(dataOff + (s64)fileRow * srcRow), row, (u64)srcRow))) { ok = false; break; }
        unsigned char *d = dst + (size_t)y * w * 4;
        for (int x = 0; x < w; ++x) {
            const unsigned char *s = row + (size_t)((int)((long)x * sw / w)) * 3;
            d[0] = s[2]; d[1] = s[1]; d[2] = s[0]; d[3] = 255;
            d += 4;
        }
    }
    free(row);
    nn::fs::CloseFile(fh);
    if (!ok) return false;
    return UploadStagingTexLocked(tex, w, h);
}

// Caller must hold s_gpuMutex.
static bool FillStagingFromRgbLocked(const uint8_t *rgb, int sw, int sh, int w, int h) {
    if (rgb == nullptr || sw <= 0 || sh <= 0) return false;
    if (!EnsureStaging((size_t)w * h * 4)) return false;
    uint8_t *dst = reinterpret_cast<uint8_t *>(s_buf.Map());
    if (dst == nullptr) return false;
    for (int y = 0; y < h; ++y) {
        const int ty = (int)((long)(h - 1 - y) * sh / h);
        const uint8_t *srcRow = rgb + (size_t)ty * sw * 3;
        uint8_t *d = dst + (size_t)y * w * 4;
        for (int x = 0; x < w; ++x) {
            const uint8_t *s = srcRow + (size_t)((int)((long)x * sw / w)) * 3;
            d[0] = s[0]; d[1] = s[1]; d[2] = s[2]; d[3] = 255;
            d += 4;
        }
    }
    return true;
}

static uint8_t *ReadWholeFile(const char *path, size_t &len) {
    nn::fs::FileHandle fh;
    if (R_FAILED(nn::fs::OpenFile(&fh, path, nn::fs::OpenMode_Read))) return nullptr;
    s64 size = 0;
    if (R_FAILED(nn::fs::GetFileSize(&size, fh)) || size <= 0 || size > (64 << 20)) {
        nn::fs::CloseFile(fh);
        return nullptr;
    }
    uint8_t *buf = (uint8_t *)malloc((size_t)size);
    if (buf == nullptr) { nn::fs::CloseFile(fh); return nullptr; }
    const Result rc = nn::fs::ReadFile(fh, 0, buf, (u64)size);
    nn::fs::CloseFile(fh);
    if (R_FAILED(rc)) { free(buf); return nullptr; }
    len = (size_t)size;
    return buf;
}

// Caller must hold s_gpuMutex.
// Streaming PNG -> NVN staging buffer directly (no large temporary allocations).
// Supports 8-bit RGB (type 2) and RGBA (type 6), non-interlaced, filters 0..4.
static bool DecodePngToStagingLocked(const uint8_t *file, size_t n, int w, int h) {
    static const uint8_t sig[8] = { 137, 80, 78, 71, 13, 10, 26, 10 };
    if (n < 8 || memcmp(file, sig, 8) != 0) return false;

    int width = 0, height = 0, colorType = 0, bitDepth = 0, interlace = 0;
    size_t off = 8;
    while (off + 12 <= n) {
        const uint32_t len = ((uint32_t)file[off] << 24) | ((uint32_t)file[off + 1] << 16) |
                             ((uint32_t)file[off + 2] << 8) | (uint32_t)file[off + 3];
        if (off + 12 + len > n) break;
        const char *type = reinterpret_cast<const char *>(file + off + 4);
        const uint8_t *data = file + off + 8;
        if (memcmp(type, "IHDR", 4) == 0 && len >= 13) {
            width     = (int)(((uint32_t)data[0] << 24) | ((uint32_t)data[1] << 16) | ((uint32_t)data[2] << 8) | data[3]);
            height    = (int)(((uint32_t)data[4] << 24) | ((uint32_t)data[5] << 16) | ((uint32_t)data[6] << 8) | data[7]);
            bitDepth  = data[8];
            colorType = data[9];
            interlace = data[12];
            break;
        }
        off += 12 + len;
    }

    if (width <= 0 || height <= 0 || width > 16384 || height > 16384 ||
        bitDepth != 8 || (colorType != 2 && colorType != 6) || interlace != 0) {
        return false;
    }

    if (!EnsureStaging((size_t)w * (size_t)h * 4)) return false;
    uint8_t *dst = reinterpret_cast<uint8_t *>(s_buf.Map());
    if (dst == nullptr) return false;

    const int bpp = (colorType == 6) ? 4 : 3;
    const size_t stride = (size_t)width * (size_t)bpp;
    const size_t rowRaw = stride + 1;

    uint8_t *inRow   = (uint8_t *)malloc(rowRaw);
    uint8_t *prevRow = (uint8_t *)malloc(stride);
    uint8_t *curRow  = (uint8_t *)malloc(stride);
    if (!inRow || !prevRow || !curRow) {
        free(inRow); free(prevRow); free(curRow);
        return false;
    }

    z_stream strm{};
    if (inflateInit(&strm) != Z_OK) {
        free(inRow); free(prevRow); free(curRow);
        return false;
    }

    int y = 0;
    size_t inPos = 0;
    bool ok = true;
    bool streamEnd = false;

    off = 8;
    while (off + 12 <= n && ok && y < height && !streamEnd) {
        const uint32_t len = ((uint32_t)file[off] << 24) | ((uint32_t)file[off + 1] << 16) |
                             ((uint32_t)file[off + 2] << 8) | (uint32_t)file[off + 3];
        if (off + 12 + len > n) break;
        const char *type = reinterpret_cast<const char *>(file + off + 4);
        const uint8_t *data = file + off + 8;

        if (memcmp(type, "IDAT", 4) == 0 && len > 0) {
            strm.next_in  = const_cast<Bytef *>(data);
            strm.avail_in = (uInt)len;

            while (strm.avail_in > 0 && y < height && ok) {
                const size_t need = rowRaw - inPos;
                strm.next_out  = inRow + inPos;
                strm.avail_out = (uInt)need;
                const int rc = inflate(&strm, Z_NO_FLUSH);
                const size_t got = need - (size_t)strm.avail_out;
                inPos += got;

                if (rc != Z_OK && rc != Z_STREAM_END && rc != Z_BUF_ERROR) {
                    ok = false;
                    break;
                }

                if (inPos == rowRaw) {
                    const int f = inRow[0];
                    if (f < 0 || f > 4) {
                        ok = false;
                        break;
                    }
                    const uint8_t *srcRow = inRow + 1;
                    const uint8_t *prev   = (y > 0) ? prevRow : nullptr;
                    for (size_t x = 0; x < stride; ++x) {
                        const int a = (x >= (size_t)bpp) ? curRow[x - bpp] : 0;
                        const int b = prev ? prev[x] : 0;
                        const int c = (prev && x >= (size_t)bpp) ? prev[x - bpp] : 0;
                        int v = srcRow[x];
                        switch (f) {
                            case 1: v += a; break;
                            case 2: v += b; break;
                            case 3: v += (a + b) >> 1; break;
                            case 4: {
                                const int pp = a + b - c;
                                const int pa = pp > a ? pp - a : a - pp;
                                const int pb = pp > b ? pp - b : b - pp;
                                const int pc = pp > c ? pp - c : c - pp;
                                v += (pa <= pb && pa <= pc) ? a : (pb <= pc ? b : c);
                                break;
                            }
                            default: break;
                        }
                        curRow[x] = (uint8_t)v;
                    }

                    // Write directly to all destination rows mapping to source row y (bottom-up for NVN).
                    for (int dy = 0; dy < h; ++dy) {
                        const int ty = (int)((long)(h - 1 - dy) * height / h);
                        if (ty != y) continue;
                        uint8_t *d = dst + (size_t)dy * (size_t)w * 4;
                        for (int dx = 0; dx < w; ++dx) {
                            const int sx = (int)((long)dx * width / w);
                            const uint8_t *s = curRow + (size_t)sx * (size_t)bpp;
                            d[0] = s[0]; d[1] = s[1]; d[2] = s[2]; d[3] = 255;
                            d += 4;
                        }
                    }

                    memcpy(prevRow, curRow, stride);
                    inPos = 0;
                    ++y;
                }

                if (rc == Z_STREAM_END) {
                    streamEnd = true;
                    break;
                }
            }
        } else if (memcmp(type, "IEND", 4) == 0) {
            break;
        }
        off += 12 + len;
    }

    inflateEnd(&strm);
    free(inRow);
    free(prevRow);
    free(curRow);

    return ok && (y == height);
}

// Loading-bg loader: dispatch on the extension (bmp / png / jpg).
static bool UploadShotToTexture(const nvn::Texture *tex, const char *path, int w, int h) {
    const char *dot = strrchr(path, '.');
    const bool isPng = dot != nullptr && EqualsIgnoreCase(dot + 1, "png");
    const bool isJpg = dot != nullptr && (EqualsIgnoreCase(dot + 1, "jpg") || EqualsIgnoreCase(dot + 1, "jpeg"));
    if (isPng) {
        size_t len = 0;
        uint8_t *file = ReadWholeFile(path, len);
        if (file == nullptr) return false;
        bool up = false;
        {
            std::lock_guard<std::mutex> lock(s_gpuMutex);
            up = DecodePngToStagingLocked(file, len, w, h) && UploadStagingTexLocked(tex, w, h);
        }
        free(file);
        return up;
    }
    if (isJpg) {
        size_t len = 0;
        uint8_t *file = ReadWholeFile(path, len);
        if (file == nullptr) return false;
        int sw = 0, sh = 0;
        uint8_t *rgb = nullptr;
        const bool dec = DecodeJpg(file, len, sw, sh, &rgb);
        free(file);
        if (!dec) return false;
        bool up = false;
        {
            std::lock_guard<std::mutex> lock(s_gpuMutex);
            up = FillStagingFromRgbLocked(rgb, sw, sh, w, h) && UploadStagingTexLocked(tex, w, h);
        }
        free(rgb);
        return up;
    }
    std::lock_guard<std::mutex> lock(s_gpuMutex);
    return UploadBmpToTextureLocked(tex, path, w, h);
}

static void *DrawSpriteOffscreen(unsigned id) {
    if (s_defSpr == nullptr || s_drawSpr == nullptr) return nullptr;
    struct alignas(16) Asp { unsigned char b[0x148]; };
    static Asp st;
    unsigned char *a = st.b;
    memset(a, 0, sizeof(st.b));
    s_defSpr(a);
    SprSetU(a, 0x00, 0u);
    SprSetU(a, 0x04, id);
    SprSetU(a, 0x08, 0x00000000u);
    SprSetF(a, 0x34, 200000.0f); SprSetF(a, 0x38, 200000.0f); SprSetF(a, 0x3C, 0.0f);
    SprSetF(a, 0x40, 1.0f); SprSetF(a, 0x44, 1.0f); SprSetF(a, 0x48, 1.0f);
    return s_drawSpr(a);
}

static bool PickShot(char *out, size_t cap) {
    static unsigned nums[4096];
    static char     names[4096][32];
    int count = 0;
    nn::fs::DirectoryHandle dh;
    if (R_FAILED(nn::fs::OpenDirectory(&dh, s_dir, nn::fs::OpenDirectoryMode_File))) return false;
    s64 got = 0;
    nn::fs::DirectoryEntry e;
    while (count < 4096 && R_SUCCEEDED(nn::fs::ReadDirectory(&got, &e, dh, 1)) && got > 0) {
        const char *nm = e.m_Name;
        int d = 0;
        unsigned v = 0;
        while (d < 9 && nm[d] >= '0' && nm[d] <= '9') { v = v * 10u + (unsigned)(nm[d] - '0'); ++d; }
        if (d == 0 || nm[d] != '.') continue;
        if (!HasShotExtension(nm + d + 1)) continue;
        bool dup = false;
        for (int i = 0; i < count; ++i) { if (nums[i] == v) { dup = true; break; } }
        if (dup) continue;
        nums[count] = v;
        strncpy(names[count], nm, sizeof(names[count]) - 1);
        names[count][sizeof(names[count]) - 1] = 0;
        ++count;
    }
    nn::fs::CloseDirectory(dh);
    if (count == 0) return false;
    const u64 t = (u64)nn::os::GetSystemTick().GetInt64Value();
    const int pick = (int)((t ^ (t >> 29)) % (u64)count);
    snprintf(out, cap, "%s/%s", s_dir, names[pick]);
    return true;
}

static void StopBg(const char *why) {
    (void)why;
    s_bgActive.store(false, std::memory_order_release);
    s_sceneChangeTick = (u64)nn::os::GetSystemTick().GetInt64Value();
    s_bgHandlePtr = nullptr;
    s_bgLogged.store(false, std::memory_order_release);
    // Keep the record and its texture alive between loading screens.
    if (s_setVisible != nullptr && s_bgHandle != 0xFFFFFFFFu) s_setVisible(s_bgHandle, 1);
    s_bgHandle = 0xFFFFFFFFu;
}

// Texture objects of the three theme backgrounds the loading AET layer can draw
// (BG_F / BG_FT / BG_T).  The per-node hook swaps only these nodes.
static void PatchBgNodes() {
    static const unsigned kBgSprites[3] = { 47669u, 47668u, 47670u };
    void *keys[4] = { nullptr, nullptr, nullptr, nullptr };
    unsigned ids[4] = { 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu };
    int keyCount = 0;
    for (unsigned id : kBgSprites) {
        void *node = DrawSpriteOffscreen(id);
        if (node == nullptr) continue;
        const float nw = *reinterpret_cast<float *>((char *)node + 0x11C);
        const float nh = *reinterpret_cast<float *>((char *)node + 0x120);
        if (nw < 1280.0f || nh < 720.0f) continue;
        void *tex = *reinterpret_cast<void **>((char *)node + 0xA0);
        if (tex == nullptr) continue;
        keys[keyCount] = tex;
        ids[keyCount] = *reinterpret_cast<unsigned *>((char *)node + 0x04);
        ++keyCount;
    }
    std::lock_guard<std::mutex> lock(s_bgMutex);
    s_bgKeyCount = keyCount;
    for (int i = 0; i < 4; ++i) {
        s_bgKeys[i] = keys[i];
        s_bgIds[i]  = ids[i];
    }
}

static void CreateBgRecord() {
    if (s_texIdAlloc == nullptr || s_texDepth == nullptr || s_texRelease == nullptr) {
        return;
    }
    char path[192];
    if (!PickShot(path, sizeof(path))) { return; }

    // Reuse the texture we created earlier in this session.
    void *existingRec = nullptr;
    const nvn::Texture *existingTex = nullptr;
    {
        std::lock_guard<std::mutex> lock(s_bgMutex);
        existingRec = s_bgRec;
        existingTex = s_bgTex;
    }
    if (existingRec != nullptr && existingTex != nullptr) {
        if (!UploadShotToTexture(existingTex, path, kBgW, kBgH)) { return; }
        PatchBgNodes();
        return;
    }

    int before = 0;
    { std::lock_guard<std::mutex> lock(s_texMutex); before = s_texRecCount; }
    const unsigned key = s_texIdAlloc(0x30000000u);
    s_capturedBgTex.store(nullptr, std::memory_order_release);
    s_captureBgTex.store(true, std::memory_order_release);
    void *rec = s_texCreate(key, 6, kBgW, kBgH, 1);
    s_captureBgTex.store(false, std::memory_order_release);
    if (rec == nullptr) return;
    const int rw = (int)*reinterpret_cast<short *>((char *)rec + 0xC);
    const int rh = (int)*reinterpret_cast<short *>((char *)rec + 0xE);
    if (rw != kBgW || rh != kBgH) { s_texRelease(rec); return; }

    const nvn::Texture *nt = s_capturedBgTex.load(std::memory_order_acquire);
    if (nt == nullptr) {
        std::lock_guard<std::mutex> lock(s_texMutex);
        for (int i = s_texRecCount - 1; i >= before; --i)
            if (s_texRecs[i].w == kBgW && s_texRecs[i].h == kBgH) {
                nt = reinterpret_cast<const nvn::Texture *>(s_texRecs[i].tex); break;
            }
        if (nt == nullptr) {
            for (int i = s_texRecCount - 1; i >= 0; --i)
                if (s_texRecs[i].w == kBgW && s_texRecs[i].h == kBgH) {
                    nt = reinterpret_cast<const nvn::Texture *>(s_texRecs[i].tex); break;
                }
        }
    }
    if (nt == nullptr) { s_texRelease(rec); return; }
    const bool up = UploadShotToTexture(nt, path, kBgW, kBgH);
    if (!up) { s_texRelease(rec); return; }
    {
        std::lock_guard<std::mutex> lock(s_bgMutex);
        s_bgRec = rec;
        s_bgTex = nt;
    }
    PatchBgNodes();
}

HOOK_DEFINE_TRAMPOLINE(LoadingBgLayerHook) {
    static void Callback(u64 self, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 a6, u64 a7) {
        Orig(self, a1, a2, a3, a4, a5, a6, a7);
        if (s_bgPending != nullptr && s_texRelease != nullptr) { s_texRelease(s_bgPending); s_bgPending = nullptr; }
        const u32 mode = LoadScreensMode();
        const u64 tick = (u64)nn::os::GetSystemTick().GetInt64Value();
        const bool shots = (mode == 2) || (mode == 0 && ((tick >> 3) & 1u) != 0);
        if (!shots) {
            s_bgActive.store(false, std::memory_order_release);
            s_bgHandlePtr = nullptr;
            return;
        }
        s_bgLogged.store(false, std::memory_order_release);
        s_bgHandlePtr = reinterpret_cast<const u32 *>(uintptr_t(self + 0x78));
        s_bgHandle = *s_bgHandlePtr;
        s_bgStartTick = (u64)nn::os::GetSystemTick().GetInt64Value();
        CreateBgRecord();
        s_bgActive.store(true, std::memory_order_release);
    }
};

// All sprite draws go through DrawSprImpl. Swap the texture of the transient
// node for BG_F/FT/T without modifying any shared object.
HOOK_DEFINE_TRAMPOLINE(DrawSprImplBgHook) {
    static void *Callback(u64 mgr, void *args) {
        void *node = Orig(mgr, args);
        void *rec = nullptr;
        bool match = false;
        if (node != nullptr && s_bgActive.load(std::memory_order_acquire)) {
            const float nw = *reinterpret_cast<float *>((char *)node + 0x11C);
            const float nh = *reinterpret_cast<float *>((char *)node + 0x120);
            if (nw >= 1280.0f && nh >= 720.0f) {
                const unsigned nid = *reinterpret_cast<unsigned *>((char *)node + 0x04);
                std::lock_guard<std::mutex> lock(s_bgMutex);
                if (s_bgRec != nullptr) {
                    for (int i = 0; i < s_bgKeyCount; ++i) {
                        if (nid == s_bgIds[i]) { match = true; rec = s_bgRec; break; }
                    }
                }
            }
        }
        if (match && rec != nullptr) {
            *reinterpret_cast<float *>((char *)node + 0x128) = 0.0f;
            *reinterpret_cast<float *>((char *)node + 0x12C) = 0.0f;
            *reinterpret_cast<float *>((char *)node + 0x130) = (float)kBgW;
            *reinterpret_cast<float *>((char *)node + 0x134) = (float)kBgH;
            s_gfxAssign((char *)node + 0x140, (char *)rec + 0x28);
            s_bgLogged.store(true, std::memory_order_release);
        }
        return node;
    }
};

int  PvBarStopPre(void* idp);
void PvBarStopPost(int stopId);

HOOK_DEFINE_TRAMPOLINE(RealStopAetBgHook) {
    static void Callback(u32 *p) {
        if (s_bgHandlePtr != nullptr && p == s_bgHandlePtr) StopBg("layer stopped");
        int stopId = PvBarStopPre(p);
        Orig(p);
        PvBarStopPost(stopId);
    }
};

void init() {
    ResolveDir();
    const uintptr_t base = exl::util::GetMainModuleInfo().m_Total.m_Start;
    s_defSpr     = reinterpret_cast<DefaultSprArgsFn>(base + 0x615240);
    s_drawSpr    = reinterpret_cast<DrawSprFn>(base + 0x612310);
    s_texIdAlloc = reinterpret_cast<TexIdAllocFn>(base + 0x66ADA0);
    s_texDepth   = reinterpret_cast<TexDepthFn>(base + 0x66A440);
    s_texCreate  = reinterpret_cast<TexCreateFn>(base + 0x66A680);
    s_texRelease = reinterpret_cast<TexReleaseFn>(base + 0x66AA00);
    s_gfxAssign  = reinterpret_cast<GfxAssignFn>(base + 0x204C70);
    s_setVisible = reinterpret_cast<SetVisibleFn>(base + 0x21FB40);

    s_playSound = reinterpret_cast<PlaySoundFn>(base + ADDR_PLAY_SOUND);

    nvn_hooks::InstallAcquireCallback(&OnAcquire);
    nvn_hooks::InstallTextureInitCallback(&OnTextureInit);

    LoadingBgLayerHook::InstallAtOffset(0x0070FB10);
    DrawSprImplBgHook::InstallAtOffset(0x00618D00);
    RealStopAetBgHook::InstallAtOffset(0x0021FAB0);

    s_getFtTheme = reinterpret_cast<GetFtThemeFn>(base + 0xC95B0);
    LoadScreensCommitHook::InstallAtOffset(0x00988E0);
    LoadScreensSeedHook::InstallAtOffset(0x009ADC0);
}

unsigned GetPresentCount() { return s_presentCount.load(std::memory_order_relaxed); }

void Request() {
    PlayShutterSound();
    const u64 now = (u64)nn::os::GetSystemTick().GetInt64Value();
    const u32 pres = s_presentCount.load(std::memory_order_relaxed);
    std::lock_guard<std::mutex> lock(s_reqMutex);
    s_pending          = true;
    s_pendingSkip      = 1;     // first present = stale frame, skip it
    s_pendingTick      = now;
    s_pendingPresentAt = pres;
}

bool IsToastActive() { return s_toastActive.load(std::memory_order_acquire); }

void DrawToast() {
    if (!s_toastActive.load(std::memory_order_acquire)) return;

    const float s = ImGui::GetIO().DisplaySize.y / 720.0f;

    const u64 freq = (u64)nn::os::GetSystemTickFrequency();
    const u64 now  = (u64)nn::os::GetSystemTick().GetInt64Value();
    const u64 start = s_toastStart.load(std::memory_order_acquire);
    const float elapsed = (freq > 0) ? (float)(now - start) / (float)freq : 1.0f;

    char txt[192];
    {
        std::lock_guard<std::mutex> lock(s_toastMutex);
        memcpy(txt, s_toast, sizeof(txt));
        txt[sizeof(txt) - 1] = 0;
    }

    const float fontSize = ImGui::GetFontSize();
    ImVec2 txtSz = ImGui::CalcTextSize(txt);
    const float padX = 14.0f * s, padY = 8.0f * s;
    const float winW = txtSz.x + padX * 2.0f;
    const float winH = txtSz.y + padY * 2.0f;

    float ease = 1.0f;
    if (elapsed < 0.28f) {
        const float t = elapsed / 0.28f;
        ease = 1.0f - (1.0f - t) * (1.0f - t);
    } else if (elapsed > 2.7f) {
        float t = (elapsed - 2.7f) / 0.3f;
        if (t > 1.0f) t = 1.0f;
        ease = 1.0f - t * t;
    }
    const float restX = 12.0f * s;
    const float offX  = restX - (winW + 24.0f * s);
    const float x     = offX + (restX - offX) * ease;

    ImGui::SetNextWindowPos(ImVec2(x, 12.0f * s), ImGuiCond_Always, ImVec2(0.0f, 0.0f));
    ImGui::SetNextWindowSize(ImVec2(winW, winH), ImGuiCond_Always);
    ImGui::SetNextWindowBgAlpha(0.92f);
    const ImGuiWindowFlags flags = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                                   ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoScrollbar |
                                   ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoSavedSettings |
                                   ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav |
                                   ImGuiWindowFlags_NoScrollWithMouse;

    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 6.0f * s);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1.5f * s);
    ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.28f, 0.88f, 0.83f, 0.40f));

    if (ImGui::Begin("###ScreenshotToast", nullptr, flags)) {
        ImDrawList* dl = ImGui::GetWindowDrawList();
        dl->PushClipRectFullScreen();
        const ImVec2 wp = ImGui::GetWindowPos();
        dl->AddText(ImGui::GetFont(), fontSize,
                    ImVec2(wp.x + padX, wp.y + (winH - txtSz.y) * 0.5f),
                    ImGui::GetColorU32(ImGuiCol_Text), txt);
        dl->PopClipRect();
    }
    ImGui::End();

    ImGui::PopStyleColor(1);
    ImGui::PopStyleVar(3);
}

void OnPresent(NVNqueue *nvnQueue, NVNwindow *nvnWindow, int textureIndex) {
    (void)nvnWindow;

    if (s_dev == nullptr) {
        s_dev = reinterpret_cast<nvn::Device *>(nvn_hooks::GetDevice());
        if (s_dev != nullptr) nvn_hooks::LoadCppProcsOnce();
    }

    if (s_bgPending != nullptr) {
        if (s_texRelease != nullptr) s_texRelease(s_bgPending);
        s_bgPending = nullptr;
    }
    if (s_loadingFrames > 0) {
        --s_loadingFrames;
        if (s_loadingFrames == 0) { DumpDraws(); DumpBinds(); DumpBoundTextures(); }
    }
    const u32 curPresent = s_presentCount.fetch_add(1, std::memory_order_relaxed) + 1;
    PollHotkey();

    bool doCapture = false;
    u64  reqTick = 0;
    u32  reqPresentAt = 0;
    bool stale = false;
    {
        const u64 now  = (u64)nn::os::GetSystemTick().GetInt64Value();
        const u64 freq = (u64)nn::os::GetSystemTickFrequency();
        std::lock_guard<std::mutex> lock(s_reqMutex);
        if (s_pending) {
            const bool fresh = !(freq > 0 && s_pendingTick != 0 && now > s_pendingTick &&
                                 now - s_pendingTick > freq / 2);
            if (!fresh) {
                s_pending = false;
                stale = true;
            } else if (s_pendingSkip > 0) {
                --s_pendingSkip;
            } else {
                s_pending = false;
                doCapture = true;
                reqTick = s_pendingTick;
                reqPresentAt = s_pendingPresentAt;
            }
        }
    }

    if (stale) {
        SetToast("Screenshot skipped (stale request%s)", "");
    } else if (doCapture) {
        const u64 now = (u64)nn::os::GetSystemTick().GetInt64Value();
        s_lastCapturePresents = curPresent - reqPresentAt;
        s_lastCaptureTicks    = now - reqTick;
        const nvn::Texture *tex = nvn_hooks::GetSwapchainTextureForBackend(textureIndex);
        if (!Capture(tex, reinterpret_cast<nvn::Queue *>(nvnQueue))) {
            bool retry = false;
            {
                std::lock_guard<std::mutex> lock(s_reqMutex);
                if (s_captureErr[0] == '\0' && !s_lastCopyLanded && s_captureRetries < 5) {
                    ++s_captureRetries;
                    s_pending          = true;
                    s_pendingSkip      = 0;
                    s_pendingTick      = now;
                    s_pendingPresentAt = curPresent;
                    retry = true;
                } else {
                    s_captureRetries = 0;
                }
            }
            if (!retry && s_captureErr[0] == '\0' && !s_lastCopyLanded) {
                SetToast("Screenshot FAILED (%s)", "gpu_copy");
            }
        } else {
            std::lock_guard<std::mutex> lock(s_reqMutex);
            s_captureRetries = 0;
        }
    }

    // Toast lifetime (~3s), driven by the same tick clock.
    if (s_toastActive.load(std::memory_order_acquire)) {
        const u64 now   = (u64)nn::os::GetSystemTick().GetInt64Value();
        const u64 freq  = (u64)nn::os::GetSystemTickFrequency();
        const u64 start = s_toastStart.load(std::memory_order_acquire);
        if (freq > 0 && now > start && now - start > freq * 3) {
            s_toastActive.store(false, std::memory_order_release);
        }
    }
}

} // namespace Screenshot
