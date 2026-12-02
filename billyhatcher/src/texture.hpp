// Textures from guest memory (texture.cpp): GX's formats decoded to RGBA8,
// cached by what they were decoded from, and the textures EFB copies make.
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>

#include "gx.hpp"

namespace billy::gx {

// BP 0x65: copy `bytes` of palette from guest memory into TMEM.
void load_tlut(uint32_t source, uint32_t tmem_address, uint32_t bytes);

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

// Once per frame: forget what hasn't been used for a while.
void textures_end_frame(Frame& frame);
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
// How a waiting thread waits for the GPU to pass a ticket (the renderer's timeline
// semaphore; true if it did within the time); null: no renderer.
using TicketWait = bool (*)(void* context, uint64_t ticket, uint64_t timeout_ns);
void set_ticket_wait(TicketWait wait, void* context);
// The game's thread: every copy to `dest` handed to the renderer is in guest memory on
// return (false: not within a quarter of a second, logged; or nothing renders).
bool await_cpu_copy(uint32_t dest);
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
void z_kept(const uint8_t* rgba);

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
    std::atomic<uint64_t> ticks_{1}, faults_{0};
    mutable std::atomic_flag lock_ = ATOMIC_FLAG_INIT;  // (a spin lock: the handler may take it, as signal handlers may)
};
// Writes the texture cache's watch has seen (faults taken), for the log.
uint64_t texture_watch_faults();

// GX's texture formats and their sizes in memory.
uint32_t texture_bytes(unsigned format, uint32_t width, uint32_t height);
// Decode one level (tests): RGBA8 out, width * height * 4 bytes.
void decode_texture(unsigned format, const uint8_t* src, uint32_t width, uint32_t height, const uint8_t* tlut,
                    unsigned tlut_format, uint8_t* out);

}  // namespace billy::gx
