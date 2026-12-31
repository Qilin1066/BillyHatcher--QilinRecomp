// Textures from guest memory (texture.cpp): GX's formats decoded to RGBA8,
// cached by what they were decoded from, and the textures EFB copies make.
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>

#include "gx.hpp"

namespace billy::gx {

// BP 0x65: copy `bytes` of palette from guest memory into TMEM.
// `tmem_address` as the palette registers give it (BP 0x65 and 0x98's low ten bits, times 512): from
// the start of TMEM's upper half, where the console keeps palettes.
void load_tlut(uint32_t source, uint32_t tmem_address, uint32_t bytes);
// BP 0x63 (GXPreLoadEntireTexture): `lines` of 32 bytes from guest memory into TMEM at `even` (bytes);
// with `type` 3 (RGBA8) each 64 bytes split, the first 32 to the even bank and the rest to `odd`.
// A texture map whose TEXIMAGE1 says preloaded (bit 21) is then read from TMEM (texture_for).
void preload_tmem(uint32_t source, uint32_t even, uint32_t odd, uint32_t lines, unsigned type);

// The texture texture map `map` names in the BP registers `bp`: its id,
// decoded into `frame` if it's new or its memory changed. Width and height
// out. -1 if the map has no address.
int32_t texture_for(const uint32_t* bp, unsigned map, Frame& frame, uint32_t& width, uint32_t& height);

// Counts the times texture_for's answers may have changed under the same registers (a cache
// invalidation, a palette load, an EFB copy, a new frame): while it stays, they are the same.
uint64_t textures_epoch();

// An EFB copy to a texture at `address` in copy format `format` (Copy::format): the id it
// becomes. Later reads of a texture of that size and depth (bits a texel) at that address
// get the copy, until the game writes that memory.
int32_t texture_from_copy(uint32_t address, uint32_t width, uint32_t height, uint32_t format, Frame& frame);

// Once per frame: forget what hasn't been used for a while (ten seconds; an EFB copy only once its
// memory has changed as well, as it can't be made again), and past kCacheEntries
// textures or kCacheBytes of them decoded, what was used least recently. Without that bound a
// palette changed every frame (a fade) makes a texture a frame, each kept ten seconds: 600 of them,
// gigabytes for a large one, and an image (one memory allocation) each, where some drivers allow
// 4096 allocations in all.
inline constexpr size_t kCacheEntries = 2048;
inline constexpr size_t kCacheBytes = size_t(512) << 20;
void textures_end_frame(Frame& frame);
// The renderer's part in it, on the recorder's thread: `make` sees each frame before it is handed over,
// and may make the images of its new textures there (Frame::made_textures) rather than leave them to the
// main thread, which is showing pictures meanwhile. Null: none; one at work is waited for.
using MakeTextures = void (*)(void* context, Frame& frame);
void set_make_textures(MakeTextures make, void* context);
// Every texture the renderer had is gone (it was made again after its device was lost): from the
// frame after the one being recorded, each is decoded and handed over again. What was only on the
// GPU, the EFB's copies, stays lost until the game copies again. Frames recorded with the textures
// of before (Frame::textures_age other than textures_age()) can't be drawn: main.cpp drops them.
// Any thread.
void textures_lost();
// The system is short of memory: at the next frame's end the textures the last frames didn't draw go.
void textures_low_memory();
uint32_t textures_age();
// BP 0x66: the GPU's texture cache was invalidated (texture data may have changed).
void textures_invalidated();

// ---- copies the CPU reads (Copy::to_memory), answered on the game's thread
//
// Small EFB copies the CPU reads from memory (Mario Kart: Double Dash!!, where this renderer
// comes from, copies 2x2 pixels of depth and reads them in its next pass: ZCaptureNode). Billy
// Hatcher reads none of its copies' memory, as far as its code shows (its GXCopyTex callers,
// 8002B96C, 8011C0B0, 80123870, copy into textures it draws with; no DCInvalidateRange is made
// on a copy's destination), and reads depth by peeking (peek_z below). The renderer
// submits the work up to such a copy as soon as it has recorded it; a read waits for that
// (await_cpu_copy). Copies are told apart by their destination (physical, MEM1).
//
// The recorder: a frame handed to the renderer, with its copies for the CPU on their way.
void cpu_copies_queued(const Frame& frame);
// The renderer: the copy to `dest` (`rgba`: 4 bytes a pixel, rows of 4 pixels; good until
// cpu_copies_reached passes `ticket`; null: not read back, memory is left) is ready once the
// GPU passes `ticket`.
void cpu_copy_submitted(uint32_t dest, uint64_t ticket, const uint8_t* rgba, uint32_t width, uint32_t height);
// The renderer: the GPU has passed `ticket`: those copies go to guest memory now.
void cpu_copies_reached(uint64_t ticket);
// The main thread: a frame taken from the recorder goes back without being drawn (after a lost
// device): its copies for the CPU won't come, and nothing waits for them.
void frame_dropped(const Frame& frame);
// How a waiting thread waits for the GPU to pass a ticket (the renderer's timeline
// semaphore; true if it did within the time); null: no renderer, and no thread is in the one
// before any more on return.
using TicketWait = bool (*)(void* context, uint64_t ticket, uint64_t timeout_ns);
void set_ticket_wait(TicketWait wait, void* context);
// The game's thread: every copy to `dest` handed to the renderer is in guest memory on
// return (false: not within a quarter of a second, logged; or nothing renders). `timeout_ns`:
// how long at most instead (0: that quarter second, or 30 s in a deterministic run), e.g. a
// test's hang guard, so a slow or loaded machine doesn't fail a check of the order alone.
bool await_cpu_copy(uint32_t dest, uint64_t timeout_ns = 0);
// Waits that found a copy not yet in memory, and their time in all (for the log).
void cpu_copy_waits(uint64_t& waits, uint64_t& ns);

// ---- the EFB's depth as the CPU peeks it (GXPeekZ, gpu.cpp)
//
// The console's CPU reads the EFB's Z itself (Billy Hatcher: the sun's flare, hidden by what is in
// front of it). Here the renderer keeps a frame's depth where the CPU can read it, at the console's
// 640x528, while the game peeks: from the first peek until two seconds without one.
//
// The game's thread: the 24-bit Z at console EFB pixel x, y in the newest frame kept, which is a
// frame or two before the one the game is drawing (nothing waits for the GPU). False when no
// frame has been kept yet (the first peeks, or nothing renders: --headless).
bool peek_z(uint32_t x, uint32_t y, uint32_t& z);
// The recorder: whether the frame being recorded keeps its depth (Frame::z_at).
bool z_peeks_wanted();
// The renderer: a frame's depth kept, kEfbZWidth x kEfbZHeight pixels of 4 bytes (Z's high,
// middle and low bytes, then 255), readable until the next call; null: none (the renderer is
// going). Returns once no peek reads the one before.
constexpr uint32_t kEfbZWidth = 640, kEfbZHeight = 528;
// `z16`: of an EFB in RGB565_Z16, which holds sixteen bits of depth: a peek reads those (the top
// sixteen of the 24 kept), as the console answers for that format.
void z_kept(const uint8_t* rgba, bool z16 = false);

// ---- texture memory watched for writes (texture.cpp)
//
// Whether a texture's bytes changed was answered by hashing them again after every cache
// invalidation and every frame: a stage's frame re-read 2.7 MB of textures, most of them loaded
// once with the stage. Instead the pages a hash read are write-protected; the first write to such
// a page afterwards faults, and the fault handler marks the page written and lets the write go
// on. A texture is hashed again only when a page under it was written since. BILLY_TEXTURE_WATCH=0
// (or a platform where protection can't be used: then the log says so once) hashes as before.
//
// Nothing may write guest memory through the kernel (a read() or ReadFile into it): a protected
// page there fails the call instead of faulting. Host code reads into its own buffers and copies.
class PageWatch {
public:
    // Watch [base, base + bytes), host memory whole pages of which are this watch's alone (base and
    // bytes multiples of page_size()). False, and nothing done, where protection can't be used.
    bool start(uint8_t* base, size_t bytes);
    void stop();  // every page writable again, the handler no longer looks here
    bool on() const { return base_ != nullptr; }
    // Protect the pages under [p, p + bytes) (inside the region); the mark to give written_since.
    // Read the bytes after this: what is written once it returns is seen. The pages it protects
    // are a run: a write to one of them marks every one of them still protected written (and
    // makes them writable), so one fault covers a texture the CPU rewrites whole.
    uint64_t protect(const uint8_t* p, size_t bytes);
    // Whether a page under [p, p + bytes) was written since protect returned `mark`.
    bool written_since(const uint8_t* p, size_t bytes, uint64_t mark) const;
    uint64_t faults() const { return faults_.load(std::memory_order_relaxed); }
    // One more for each write seen, before the write lands: while it stands still, whatever wasn't
    // written since some mark still isn't. (Read it before asking written_since.)
    uint64_t writes_seen() const { return seen_.load(std::memory_order_acquire); }
    static size_t page_size();
    // The fault handler's part: the write at `address` is to a page this watch protected (now
    // marked written and writable again: the write can be retried), or not.
    bool fault(const void* address);

private:
    uint8_t* base_ = nullptr;
    size_t pages_ = 0, page_ = 0;
    std::unique_ptr<std::atomic<uint64_t>[]> written_;  // each page's last write (a tick of ticks_), 0 none
    std::unique_ptr<std::atomic<uint8_t>[]> protected_;
    struct Run {
        uint32_t first, last;  // the pages the protect() call that protected a page covered (under lock_)
    };
    std::unique_ptr<Run[]> run_;
    void take_lock();
    std::atomic<uint64_t> ticks_{1}, faults_{0}, seen_{0};
    mutable std::atomic_flag lock_ = ATOMIC_FLAG_INIT;  // (a spin lock: the handler may take it, as signal handlers may)
};
// Writes the texture cache's watch has seen (faults taken), for the log.
uint64_t texture_watch_faults();
// The same watch for what else is read from guest memory (the recorder's kept runs), where
// texture_watch_on() (it starts at its first use): PageWatch's calls for bytes inside MEM1.
bool texture_watch_on();
uint64_t watch_guest(const uint8_t* p, size_t bytes);
bool guest_written_since(const uint8_t* p, size_t bytes, uint64_t mark);
uint64_t guest_writes_seen();

// GX's texture formats and their sizes in memory.
uint32_t texture_bytes(unsigned format, uint32_t width, uint32_t height);
// Decode one level (tests): RGBA8 out, width * height * 4 bytes.
void decode_texture(unsigned format, const uint8_t* src, uint32_t width, uint32_t height, const uint8_t* tlut,
                    unsigned tlut_format, uint8_t* out);

// ---- texture packs: textures dumped to PNG files, and PNG files drawn in their place (texture.cpp)
//
// A texture is known by what the game gave the GPU for it, not where: a hash of its bytes in guest
// memory (every mip level the sampler reaches), its format, size and level count, and for the
// palette formats (C4, C8, C14X2) a second hash of the palette's colours and format, so one
// picture under two palettes is two textures. Its file is <hash>_<format>_<width>x<height>.png,
// with _<palette hash> before .png for a palette format: 1a2b3c4d5e6f7a8b_CMPR_128x64.png,
// 0123456789abcdef_C8_64x64_fedcba9876543210.png. The hashes are a file format: the same bytes
// give the same name on every system and in every version (pack_id must never change).
//
// Dumping saves each texture decoded, once a run, as RGBA8 (its first level), to the dump folder;
// a file already there is kept. A place in memory whose texture changes three times running within
// half a second of the last (a movie's frame, an animation the CPU writes) is not dumped again until
// it rests. Loading: every PNG so named in the load folder, or in folders inside it, is drawn in that
// texture's place, at any size; its mip levels are made (2x2 averages) as many as the original has,
// plus one for each doubling of its size, and the draw's LOD range moves by those (Texture::lod_shift),
// so the same distances pick the same detail. The files are read, written and given their levels on
// a thread of their own: the game's thread never waits for the disk (the original is drawn until its
// replacement is ready, a frame or two). Textures are hashed for this only while there is something
// to dump or replace, and then only when one is decoded (new, or its memory written), never per frame.
struct PackId {
    uint64_t texture = 0;  // the bytes, format, size and levels
    uint64_t palette = 0;  // the palette's colours and format (the palette formats only)
    bool operator==(const PackId&) const = default;
};
// `palette`: the palette's entries, 2 bytes each (null for the other formats).
PackId pack_id(unsigned format, uint32_t width, uint32_t height, uint32_t levels, const uint8_t* data, size_t bytes,
               const uint8_t* palette, size_t palette_bytes, unsigned palette_format);
std::string pack_name(const PackId& id, unsigned format, uint32_t width, uint32_t height);
// A file name made by pack_name (any case): its identity. False for any other name.
bool parse_pack_name(std::string_view file_name, PackId& id);
// GX's name for a texture format (I4 ... CMPR); "F<n>" for one that isn't.
std::string texture_format_name(unsigned format);
// The folders, empty for off (any thread; the game's thread takes them at its next frame's end, after
// the load folder has been read: every texture is then decoded again). The same ones again read the
// load folder again, and only the textures whose file is new, edited (its time or size) or gone are
// decoded again: a pack is changed while the game runs (the menu's Reload).
void set_texture_packs(const std::filesystem::path& load, const std::filesystem::path& dump);
// The largest texture the GPU takes, each way (the renderer's, from its limits; 0: no limit). A
// replacement larger (16384 pixels where the GPU takes 4096) is halved until it fits, as its levels
// would be, where making it would have failed.
void set_largest_texture(uint32_t pixels);
// Until the packs' thread has nothing left to do (tests).
void wait_texture_packs();
// Since start-up, for the log.
struct PackStats {
    uint64_t files = 0;     // replacements in the load folder now
    uint64_t hashed = 0;    // textures hashed for their identity, and the time that took
    uint64_t hash_ns = 0;
    uint64_t replaced = 0;  // textures drawn as a replacement
    uint64_t dumped = 0;    // files written to the dump folder
    uint64_t kept = 0;      // ... found there already
    uint64_t skipped = 0;   // not dumped: their place in memory changes too often
    uint64_t dropped = 0;   // not dumped: the writer was 64 MB behind
};
PackStats texture_pack_stats();

}  // namespace billy::gx
