// Start the lifted entry point and report the first missing hardware operation.
#include "boot_mmio.hpp"
#include "boot_threads.hpp"
#ifdef QILIN_BOOT_VULKAN
#include "boot_vulkan.hpp"
#endif
#include "command_line.hpp"
#include "dol.hpp"
#include "functions.hpp"
#include "movie_rel.hpp"
#include "rel.hpp"
#include "sha256.hpp"
#include "path.hpp"
#include "qilin/disc/disc.hpp"
#ifdef _WIN32
#include "boot_audio_win.hpp"
#include <xinput.h>
#ifdef QILIN_BOOT_VULKAN
#include <vulkan/vulkan_win32.h>
#endif
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <fstream>
#include <future>
#include <mutex>
#include <optional>
#include <print>
#include <span>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace {
qilin::BootMmio boot_mmio;
bool dispatching_boot_interrupt = false;
unsigned disc_reads = 0;
unsigned gx_draws = 0, xfb_copies = 0, gx_texture_copies = 0, gx_indirect = 0, gx_depth_reads = 0;
bool gx_logged_rgba6 = false, gx_logged_nonfinite_write = false;
uint64_t gx_submissions = 0, gx_presented_frames = 0, host_audio_frames = 0;
unsigned gx_projected = 0, gx_invalid_projection = 0;
struct BootInput {
    struct Press {
        unsigned frame;
        unsigned length;
        uint16_t buttons;
        const char* name;
        bool logged = false;
    };

    bool xinput = false;
    std::vector<Press> presses;
};
struct ScheduledCapture {
    unsigned frame;
    const char* path;
};
bool trace_scripted_si = false;
uint16_t last_scripted_buttons = 0;
std::array<unsigned, 32> interrupt_count{};
std::atomic<bool> boot_deadline_expired{false};
unsigned boot_xfb_limit = 0;
qilin::BootThreads* boot_threads = nullptr;
#ifdef QILIN_BOOT_VULKAN
qilin::BootVulkan* capture_renderer = nullptr;
const char* capture_output = nullptr;
std::span<const ScheduledCapture> scheduled_captures;

void record_vulkan_progress(const qilin::BootVulkan& renderer) {
    gx_submissions = renderer.submissions();
    if (renderer.presented_frames() && !gx_presented_frames)
        qilin::rt::log("Presented the first XFB through the Vulkan swapchain");
    gx_presented_frames = renderer.presented_frames();
}

bool capture_boot_frame(const char* path) {
    if (!path) return true;
    if (!capture_renderer) return false;
    try {
        const auto frame = capture_renderer->capture_xfb();
        if (!frame) {
            qilin::rt::log("No completed XFB frame is available to capture");
            return false;
        }
        std::ofstream output(qilin::native_path(path), std::ios::binary | std::ios::noreplace);
        if (!output) throw std::runtime_error("Could not create the requested capture file");
        output << "P6\n" << frame->width << ' ' << frame->height << "\n255\n";
        std::vector<char> rgb(std::size_t{frame->width} * frame->height * 3);
        for (std::size_t i = 0; i < rgb.size() / 3; ++i)
            std::memcpy(rgb.data() + 3 * i, frame->rgba.data() + 4 * i, 3);
        output.write(rgb.data(), static_cast<std::streamsize>(rgb.size()));
        output.close();
        if (!output) throw std::runtime_error("Could not finish writing the capture file");
        qilin::rt::log("Captured the last complete %ux%u XFB to %s", frame->width, frame->height, path);
        return true;
    } catch (const std::exception& error) {
        qilin::rt::log("XFB capture: %s", error.what());
        return false;
    }
}
#endif
void check_deadline(qilin::rt::Cpu& cpu);

#if defined(_WIN32) && defined(QILIN_BOOT_VULKAN)
class BootWindow {
    HWND window_ = nullptr;
    std::atomic<bool> closed_ = false;
    std::jthread thread_;

    static LRESULT CALLBACK event(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
        if (message == WM_DESTROY) {
            PostQuitMessage(0);
            return 0;
        }
        return DefWindowProcW(window, message, wparam, lparam);
    }

public:
    BootWindow() {
        std::promise<HWND> ready;
        auto handle = ready.get_future();
        thread_ = std::jthread([this, &ready] {
            constexpr auto name = L"QilinBillyHatcherVulkan";
            const auto instance = GetModuleHandleW(nullptr);
            WNDCLASSW window_class{};
            window_class.lpfnWndProc = event;
            window_class.hInstance = instance;
            window_class.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));
            window_class.lpszClassName = name;
            if (!RegisterClassW(&window_class)) {
                ready.set_value(nullptr);
                return;
            }
            constexpr DWORD style = WS_OVERLAPPEDWINDOW;
            RECT bounds{0, 0, 960, 720};
            AdjustWindowRect(&bounds, style, FALSE);
            const auto window = CreateWindowExW(0, name, L"Billy Hatcher QilinRecomp", style, CW_USEDEFAULT, CW_USEDEFAULT,
                                                bounds.right - bounds.left, bounds.bottom - bounds.top,
                                                nullptr, nullptr, instance, nullptr);
            if (window) ShowWindow(window, SW_SHOWNOACTIVATE);
            ready.set_value(window);
            if (window) {
                MSG message{};
                while (GetMessageW(&message, nullptr, 0, 0) > 0) {
                    TranslateMessage(&message);
                    DispatchMessageW(&message);
                }
            }
            closed_.store(true, std::memory_order_release);
            UnregisterClassW(name, instance);
        });
        window_ = handle.get();
        if (!window_) throw std::runtime_error("Could not create the Windows Vulkan output window");
    }

    ~BootWindow() {
        if (!closed()) PostMessageW(window_, WM_CLOSE, 0, 0);
    }
    bool closed() const { return closed_.load(std::memory_order_acquire); }

    qilin::BootVulkan::Output output() {
        return {VK_KHR_WIN32_SURFACE_EXTENSION_NAME, this,
            [](void* context, VkInstance instance) {
                const auto& target = *static_cast<BootWindow*>(context);
                const auto function = reinterpret_cast<PFN_vkCreateWin32SurfaceKHR>(
                    vkGetInstanceProcAddr(instance, "vkCreateWin32SurfaceKHR"));
                if (!function) throw std::runtime_error("Vulkan Win32 surface creation is unavailable");
                const VkWin32SurfaceCreateInfoKHR info{.sType = VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR,
                    .hinstance = GetModuleHandleW(nullptr), .hwnd = target.window_};
                VkSurfaceKHR surface = VK_NULL_HANDLE;
                if (function(instance, &info, nullptr, &surface) != VK_SUCCESS)
                    throw std::runtime_error("Could not create the Vulkan Win32 surface");
                return surface;
            },
            [](void* context) {
                const auto& target = *static_cast<BootWindow*>(context);
                RECT client{};
                if (target.closed() || !GetClientRect(target.window_, &client)) return VkExtent2D{};
                return VkExtent2D{uint32_t(client.right - client.left), uint32_t(client.bottom - client.top)};
            }};
    }
};

BootWindow* boot_window = nullptr;
#endif

#ifdef _WIN32
std::optional<qilin::BootPad> read_xinput(void*, unsigned port) {
    XINPUT_STATE state{};
    if (XInputGetState(port, &state) != ERROR_SUCCESS) return std::nullopt;
    const auto& gamepad = state.Gamepad;
    qilin::BootPad pad;
    constexpr std::pair<uint16_t, uint16_t> buttons[]{
        {XINPUT_GAMEPAD_A, 0x0100}, {XINPUT_GAMEPAD_B, 0x0200}, {XINPUT_GAMEPAD_X, 0x0400},
        {XINPUT_GAMEPAD_Y, 0x0800}, {XINPUT_GAMEPAD_START, 0x1000}, {XINPUT_GAMEPAD_RIGHT_SHOULDER, 0x0010},
        {XINPUT_GAMEPAD_LEFT_SHOULDER, 0x0040}, {XINPUT_GAMEPAD_DPAD_UP, 0x0008}, {XINPUT_GAMEPAD_DPAD_DOWN, 0x0004},
        {XINPUT_GAMEPAD_DPAD_LEFT, 0x0001}, {XINPUT_GAMEPAD_DPAD_RIGHT, 0x0002},
    };
    for (auto [source, target] : buttons)
        if (gamepad.wButtons & source) pad.buttons |= target;
    const auto axis = [](int value, int deadzone) {
        if (value > deadzone) return uint8_t(128 + (value - deadzone) * 127 / (32767 - deadzone));
        if (value < -deadzone) return uint8_t(128 + (value + deadzone) * 128 / (32768 - deadzone));
        return uint8_t{128};
    };
    pad.stick_x = axis(gamepad.sThumbLX, XINPUT_GAMEPAD_LEFT_THUMB_DEADZONE);
    pad.stick_y = axis(gamepad.sThumbLY, XINPUT_GAMEPAD_LEFT_THUMB_DEADZONE);
    pad.c_x = axis(gamepad.sThumbRX, XINPUT_GAMEPAD_RIGHT_THUMB_DEADZONE);
    pad.c_y = axis(gamepad.sThumbRY, XINPUT_GAMEPAD_RIGHT_THUMB_DEADZONE);
    pad.trigger_l = (pad.buttons & 0x0040u) ? uint8_t{255} : gamepad.bLeftTrigger;
    pad.trigger_r = gamepad.bRightTrigger;
    if (pad.trigger_l >= 224u) pad.buttons |= 0x0040u;
    if (pad.trigger_r >= 224u) pad.buttons |= 0x0020u;
    return pad;
}
#endif

void cache_sync(qilin::rt::Cpu&) {
    // Mario Kart replaces the same SDK cache routines on coherent guest RAM.
    std::atomic_thread_fence(std::memory_order_seq_cst);
}

void enable_locked_cache(qilin::rt::Cpu& cpu) {
    if (cpu.msr & qilin::rt::Cpu::kProblemState)
        qilin::rt::fatal(&cpu, "locked-cache configuration requires supervisor mode");
    constexpr uint32_t machine_check_enable = 1u << 12;
    constexpr uint32_t locked_cache_controls = 0x100F0000u;
    cpu.msr |= machine_check_enable;
    cpu.hid2 |= locked_cache_controls & qilin::rt::Cpu::kHid2Writable;
    // The runtime reserves the locked-cache mapping at startup.
    std::memset(qilin::rt::guest_ptr(0xE0000000u), 0, 16u * 1024u);
}

void configure_boot_memory(qilin::rt::Cpu& cpu) {
    constexpr uint32_t configure_24_mib = 0x801D6B3Cu;
    constexpr uint32_t translation_enabled = 0x30u;
    // This trampoline temporarily disables translation to install the cached
    // 24 MiB mapping that the runtime already provides, then returns via SRR0.
    if (cpu.r[3] != configure_24_mib || (cpu.msr & qilin::rt::Cpu::kProblemState))
        qilin::rt::fatal(&cpu, "unsupported boot memory configuration target %08X", cpu.r[3]);
    cpu.msr |= translation_enabled;
    cpu.r[3] = cpu.lr;
}

void set_write_gather_address(qilin::rt::Cpu& cpu) {
    constexpr uint32_t gx_pipe_physical = 0x0C008000u;
    if ((cpu.msr & qilin::rt::Cpu::kProblemState) || cpu.r[3] != gx_pipe_physical)
        qilin::rt::fatal(&cpu, "unsupported write-gather address %08X", cpu.r[3]);
    boot_mmio.gx().reset_gather();
}

void enter_movie_rel(qilin::rt::Cpu& cpu) {
    using namespace qilin;
    if (cpu.r[3] != movie_rel::address)
        rt::fatal(&cpu, "movie REL was linked at %08X, expected %08X", cpu.r[3], movie_rel::address);
    for (const auto& section : gen::kMovieText) {
        const std::span<const uint8_t> bytes{rt::guest_ptr(section.address), section.size};
        if (sha256_hex(bytes) != section.sha256)
            rt::fatal(&cpu, "movie REL executable section %08X differs from the locally linked code", section.address);
    }
    rt::log("Movie REL: verified linked text, entering ahead-of-time prolog");
    rt::wrapped(movie_rel::prolog)(cpu);
    rt::log("Movie REL: native prolog returned");
}

constexpr qilin::rt::Provided kBootReplacements[] = {
    {qilin::movie_rel::prolog, "MovieRelProlog", enter_movie_rel},
    {0x801D1CD8u, "PPCSync", cache_sync},
    {0x801D1D7Cu, "PPCMtwpar", set_write_gather_address},
    {0x801D39CCu, "DCFlushRange", cache_sync},
    {0x801D39FCu, "DCStoreRange", cache_sync},
    {0x801D3ADCu, "LCEnable", enable_locked_cache},
    {0x801D6C3Cu, "ConfigureBootMemory", configure_boot_memory},
    {0x801D4230u, "OSLoadContext", [](qilin::rt::Cpu& cpu) { boot_threads->load(cpu); }},
    {0x801D8A7Cu, "SelectThread", [](qilin::rt::Cpu& cpu) { boot_threads->select(cpu); }},
};

bool read_disc(const void* context, uint64_t offset, std::span<uint8_t> out) {
    const auto& disc = *static_cast<const qilin::disc::Disc*>(context);
    const auto result = disc.read(offset, out);
    if (!result) {
        std::println(stderr, "{}", result.error());
        return false;
    }
    ++disc_reads;
    return true;
}

void advance_boot_mmio(uint32_t address) {
    if (address - 0xCC002000u < 0x2000u || address - 0xCC005000u < 0x100u)
        boot_mmio.tick(qilin::rt::time_base());
}

uint32_t read_boot_mmio(qilin::rt::Cpu& cpu, uint32_t address, unsigned size) {
    advance_boot_mmio(address);
    if (const auto value = boot_mmio.read(address, size)) {
        if (trace_scripted_si && address == 0xCC006404u && size == 4u) {
            const auto buttons = static_cast<uint16_t>((*value >> 16) & 0x1F0Fu);
            if (buttons != last_scripted_buttons) {
                last_scripted_buttons = buttons;
                qilin::rt::log("Guest read SI port 1 buttons %04X at XFB %u", unsigned(buttons), xfb_copies);
            }
        }
        check_deadline(cpu);
        return *value;
    }
    qilin::rt::fatal(&cpu, "load of %u bytes from hardware register %08X: not handled", size, address);
}

void write_boot_mmio(qilin::rt::Cpu& cpu, uint32_t address, uint32_t value, unsigned size) {
    advance_boot_mmio(address);
    const std::span mem1{qilin::rt::guest_ptr(qilin::kMem1Base), qilin::kMem1Size};
    if (boot_mmio.write(address, size, value, mem1)) {
        if (!gx_logged_nonfinite_write && boot_mmio.gx().is_pipe(address) &&
            (boot_mmio.gx().xf_state(0xB4u) & 0x7F800000u) == 0x7F800000u) {
            gx_logged_nonfinite_write = true;
            qilin::rt::log("First non-finite projected XF write at %u draws, LR %08X, r3 %08X r4 %08X r5 %08X",
                           gx_draws, cpu.lr, cpu.r[3], cpu.r[4], cpu.r[5]);
        }
        check_deadline(cpu);
        if (const auto* task = boot_mmio.boot_dsp_task())
            qilin::rt::fatal(&cpu, "DSP task at %08X, %u bytes, load %04X, entry %04X, data %u bytes: no lifted DSP program",
                             task->source, unsigned(task->length), unsigned(task->load_address),
                             unsigned(task->entry), unsigned(task->data_length));
        return;
    }
    if (const auto* stop = boot_mmio.gx().stop()) {
        if (const auto& copy = boot_mmio.gx().framebuffer_copy(); stop->opcode == 0x61 && stop->reg == 0x52 && copy)
            qilin::rt::log("GX EFB copy: %ux%u at %u,%u to %s %08X, stride %u, control %06X, scale %03X, format %u",
                           copy->width, copy->height, copy->x, copy->y, copy->to_xfb ? "XFB" : "texture",
                           copy->destination, copy->stride, copy->control, copy->y_scale, copy->pixel_format);
        if (const auto& draw = boot_mmio.gx().draw(); (stop->opcode & 0xC0u) == 0x80u && draw) {
            const auto& gx = boot_mmio.gx();
            const auto vat = static_cast<uint8_t>(draw->opcode & 7u);
            qilin::rt::log("GX draw: opcode %02X, %u vertices, %u bytes per vertex, VCD %08X %08X, VAT %08X %08X %08X",
                           unsigned(draw->opcode), unsigned(draw->count), unsigned(draw->stride),
                           gx.cp_state(0x50), gx.cp_state(0x60), gx.cp_state(0x70 + vat),
                           gx.cp_state(0x80 + vat), gx.cp_state(0x90 + vat));
            qilin::rt::log("GX pixel state: Z %06X, blend %06X, destination alpha %06X, PE %06X",
                           gx.bp_state(0x40), gx.bp_state(0x41), gx.bp_state(0x42), gx.bp_state(0x43));
            qilin::rt::log("GX TEV: gen %06X order %06X alpha test %06X stage 0 %06X %06X stage 1 %06X %06X fog %06X",
                           gx.bp_state(0), gx.bp_state(0x28), gx.bp_state(0xF3), gx.bp_state(0xC0),
                           gx.bp_state(0xC1), gx.bp_state(0xC2), gx.bp_state(0xC3), gx.bp_state(0xF1));
            qilin::rt::log("GX texture 0: mode %06X %06X image %06X address %06X",
                           gx.bp_state(0x80), gx.bp_state(0x84), gx.bp_state(0x88), gx.bp_state(0x94));
            const auto order1 = gx.bp_state(0x28) >> 12;
            if ((gx.bp_state(0) & 0x3C00u) && (order1 & 0x40u)) {
                const auto map1 = order1 & 7u;
                const auto unit1 = (map1 & 3u) + (map1 >= 4u ? 0x20u : 0u);
                qilin::rt::log("GX texture %u: mode %06X %06X image %06X address %06X, coord1 XF %08X %08X, CP matrix %08X",
                               map1, gx.bp_state(static_cast<uint8_t>(0x80 + unit1)), gx.bp_state(static_cast<uint8_t>(0x84 + unit1)),
                               gx.bp_state(static_cast<uint8_t>(0x88 + unit1)), gx.bp_state(static_cast<uint8_t>(0x94 + unit1)),
                               gx.xf_state(0x1041), gx.xf_state(0x1051), gx.cp_state(0x30));
            }
            if (((gx.bp_state(0) >> 10) & 15u) >= 2u) {
                const auto order2 = gx.bp_state(0x29) & 0xFFFu;
                qilin::rt::log("GX TEV stage 2: order %06X color %06X alpha %06X indirect %06X konst %06X",
                               order2, gx.bp_state(0xC4), gx.bp_state(0xC5), gx.bp_state(0x12), gx.bp_state(0xF7));
                if (order2 & 0x40u) {
                    const auto map = order2 & 7u;
                    const auto unit = (map & 3u) + (map >= 4u ? 0x20u : 0u);
                    qilin::rt::log("GX TEV stage 2 texture %u: mode %06X %06X image %06X address %06X",
                                   map, gx.bp_state(static_cast<uint8_t>(0x80 + unit)), gx.bp_state(static_cast<uint8_t>(0x84 + unit)),
                                   gx.bp_state(static_cast<uint8_t>(0x88 + unit)), gx.bp_state(static_cast<uint8_t>(0x94 + unit)));
                }
            }
            if (gx.bp_state(0) & 0x70000u) {
                const auto indirect = gx.bp_state(0x27);
                const auto map = indirect & 7u;
                const auto unit = (map & 3u) + (map >= 4u ? 0x20u : 0u);
                qilin::rt::log("GX indirect: reference %06X scales %06X %06X, stages %06X %06X, matrix %06X %06X %06X",
                               indirect, gx.bp_state(0x25), gx.bp_state(0x26), gx.bp_state(0x10), gx.bp_state(0x11),
                               gx.bp_state(6), gx.bp_state(7), gx.bp_state(8));
                qilin::rt::log("GX indirect texture %u: mode %06X %06X image %06X address %06X, texgen2 XF %08X %08X",
                               map, gx.bp_state(static_cast<uint8_t>(0x80 + unit)), gx.bp_state(static_cast<uint8_t>(0x84 + unit)),
                               gx.bp_state(static_cast<uint8_t>(0x88 + unit)), gx.bp_state(static_cast<uint8_t>(0x94 + unit)),
                               gx.xf_state(0x1042), gx.xf_state(0x1052));
            }
            qilin::rt::log("GX XF: channels %08X color %08X alpha %08X texgen %08X %08X %08X projection %08X",
                           gx.xf_state(0x1009), gx.xf_state(0x100E), gx.xf_state(0x1010),
                           gx.xf_state(0x103F), gx.xf_state(0x1040), gx.xf_state(0x1050), gx.xf_state(0x1026));
        }
        if (stop->list_address)
            qilin::rt::log("GX display list %08X at byte %u", *stop->list_address, stop->list_offset);
        qilin::rt::log("Boot graphics: %u draws, %u XFB copies, %u texture copies, %u depth reads, %u indirect draws, %u projected draws, %u invalid projections, %llu Vulkan submissions, %llu presents",
                       gx_draws, xfb_copies, gx_texture_copies, gx_depth_reads, gx_indirect, gx_projected, gx_invalid_projection,
                       static_cast<unsigned long long>(gx_submissions), static_cast<unsigned long long>(gx_presented_frames));
#ifdef QILIN_BOOT_VULKAN
        capture_boot_frame(capture_output);
#endif
        qilin::rt::fatal(&cpu, "GX FIFO at byte %llu, opcode %02X, register %02X: %s",
                         static_cast<unsigned long long>(stop->stream_offset), unsigned(stop->opcode),
                         unsigned(stop->reg), stop->reason);
    }
    if (address == 0xCC00680Cu) {
        const auto status = *boot_mmio.read(0xCC006800u, 4);
        const auto data = *boot_mmio.read(0xCC006810u, 4);
        qilin::rt::log("EXI channel 0 rejected a transfer: status %08X, data %08X", status, data);
        if (value == 0x35u && (status & 0x380u) == 0x100u && data == 0x07F3C000u)
            qilin::rt::log("This IPL Western font read needs --western-font <font_western.bin>");
    }
    qilin::rt::fatal(&cpu, "store of %u bytes (%08X) to hardware register %08X: not handled", size, value, address);
}

void check_deadline(qilin::rt::Cpu& cpu) {
#if defined(_WIN32) && defined(QILIN_BOOT_VULKAN)
    if (boot_window && boot_window->closed()) {
        std::exit(capture_boot_frame(capture_output) ? EXIT_SUCCESS : EXIT_FAILURE);
    }
#endif
    const bool xfb_limit_reached = boot_xfb_limit && xfb_copies >= boot_xfb_limit;
    if (xfb_limit_reached || boot_deadline_expired.load(std::memory_order_relaxed)) {
        qilin::rt::log("Boot I/O: %u disc reads, %u SI IRQs, %u DI IRQs, %u VI IRQs, pending OS IRQs %08X, %llu host audio frames",
                       disc_reads, interrupt_count[20], interrupt_count[21], interrupt_count[24],
                       boot_mmio.pending_os_interrupts(), static_cast<unsigned long long>(host_audio_frames));
        qilin::rt::log("Boot graphics: %u draws, %u XFB copies, %u texture copies, %u depth reads, %u indirect draws, %u projected draws, %u invalid projections, %llu Vulkan submissions, %llu presents",
                       gx_draws, xfb_copies, gx_texture_copies, gx_depth_reads, gx_indirect, gx_projected, gx_invalid_projection,
                       static_cast<unsigned long long>(gx_submissions), static_cast<unsigned long long>(gx_presented_frames));
#ifdef QILIN_BOOT_VULKAN
        const bool captured = capture_boot_frame(capture_output);
        if (xfb_limit_reached) {
            qilin::rt::log("Boot probe reached XFB %u", boot_xfb_limit);
            std::exit(captured ? EXIT_SUCCESS : EXIT_FAILURE);
        }
#endif
        qilin::rt::fatal(&cpu, "boot probe reached its time limit");
    }
}

// Deliver SDK device callbacks at an idle point or a polled loop back edge.
// The handler gets a separate CPU snapshot and a guest stack below the
// interrupted stack pointer. Its register writes stay in the snapshot.
void dispatch_boot_interrupt(qilin::rt::Cpu& cpu) {
    using namespace qilin;
    constexpr uint32_t external_interrupt_enable = 1u << 15;
    constexpr uint32_t user_mask = 0x800000C4u;
    constexpr uint32_t os_mask = 0x800000C8u;
    constexpr uint32_t current_context = 0x800000D4u;
    constexpr uint32_t disable_scheduler = 0x801D8798u;
    constexpr uint32_t enable_scheduler = 0x801D87D8u;
    constexpr uint32_t interrupt_table = 0x80003040u;

    check_deadline(cpu);
    boot_mmio.tick(rt::time_base());
    if (dispatching_boot_interrupt || !(cpu.msr & external_interrupt_enable)) return;
    uint32_t delivered = 0;
    // Allow each source once per check, even if a level is already raised
    // again, so a busy device cannot hold off the other pending callbacks.
    const auto interrupt_stack = (cpu.r[1] - 0x100u) & ~15u;
    for (;;) {
        const auto pending = boot_mmio.pending_os_interrupts() & ~delivered;
        if (!pending) break;
        const auto available = pending & ~(rt::peek32(user_mask) | rt::peek32(os_mask));
        if (!available) break;

        const auto number = static_cast<unsigned>(std::countl_zero(available));
        delivered |= 0x80000000u >> number;
        const auto handler = rt::peek32(interrupt_table + number * 4);
        ++interrupt_count[number];
        if (!handler) rt::fatal(&cpu, "boot interrupt %u has no guest handler", number);
        if (cpu.r[1] < kMem1Base + 0x100u || cpu.r[1] > kMem1Base + kMem1Size)
            rt::fatal(&cpu, "no MEM1 stack for boot interrupt %u", number);

        auto irq = cpu;
        irq.msr &= ~external_interrupt_enable;
        irq.r[1] = interrupt_stack;
        rt::poke32(irq.r[1], cpu.r[1]);
        irq.lr = 0;
        dispatching_boot_interrupt = true;
        rt::call(irq, disable_scheduler);
        irq.r[3] = number;
        irq.r[4] = rt::peek32(current_context);
        rt::call(irq, handler);
        rt::call(irq, enable_scheduler);
        dispatching_boot_interrupt = false;
#if defined(_WIN32) && defined(QILIN_BOOT_VULKAN)
        if (number == 24 && boot_window && capture_renderer) {
            try {
                static bool logged_scanout = false;
                const auto address = boot_mmio.scanout_address();
                if (capture_renderer->select_scanout(address) && !logged_scanout) {
                    qilin::rt::log("VI selected XFB %08X through the Vulkan swapchain", *address);
                    logged_scanout = true;
                }
                record_vulkan_progress(*capture_renderer);
            } catch (const std::exception& error) {
                rt::fatal(&cpu, "Vulkan VI scanout: %s", error.what());
            }
        }
#endif
        // The timer is hardware state and can be rearmed by the handler.
        cpu.dec_value = irq.dec_value;
        cpu.dec_written_at = irq.dec_written_at;
    }
    if (delivered) boot_threads->reschedule_after_interrupt(cpu, interrupt_stack);
}

// Adapted from Mario Kart QilinRecomp's GameCube boot code. The disc reader
// supplies the original header, BI2 and FST at run time.
void write_disc_boot_info(const qilin::disc::Disc& disc, uint32_t image_end) {
    using namespace qilin;
    constexpr uint32_t mem_end = kMem1Base + kMem1Size;
    const auto header = disc.boot_bin();
    const auto bi2 = disc.bi2_bin();
    const auto fst = disc.fst();
    const auto fst_max = disc.header().fst_max_size;
    if (fst.empty() || fst.size() > fst_max || fst_max > 0x00400000u)
        rt::fatal(nullptr, "invalid size for the disc file table");
    const uint32_t fst_at = (mem_end - fst_max) & ~31u;
    const uint32_t bi2_at = fst_at - qilin::disc::kBi2Size;
    if (bi2_at < image_end)
        rt::fatal(nullptr, "the disc file table and BI2 overlap the loaded DOL");
    const uint32_t simulated = read_be32(bi2.data() + 4);
    if (read_be32(bi2.data()) || (simulated && simulated != kMem1Size))
        rt::fatal(nullptr, "this probe expects a retail GameCube without a debug monitor");

    std::memcpy(rt::guest_ptr(kMem1Base), header.data(), 0x20);
    std::memcpy(rt::guest_ptr(fst_at), fst.data(), fst.size());
    std::memcpy(rt::guest_ptr(bi2_at), bi2.data(), bi2.size());
    rt::poke32(0x80000020u, 0x0D15EA5Eu);
    rt::poke32(0x80000024u, 1);
    rt::poke32(0x80000028u, kMem1Size);
    rt::poke32(0x8000002Cu, 3); // Retail HW2.
    rt::poke32(0x80000034u, fst_at);
    rt::poke32(0x80000038u, fst_at);
    rt::poke32(0x8000003Cu, fst_max);
    rt::poke32(0x800000CCu, 0); // NTSC.
    rt::poke32(0x800000D0u, 0x01000000u); // ARAM size.
    rt::poke32(0x800000ECu, mem_end);
    rt::poke32(0x800000F0u, kMem1Size);
    rt::poke32(0x800000F4u, bi2_at);
    rt::poke32(0x800000F8u, 162000000u);
    rt::poke32(0x800000FCu, 486000000u);
}

std::vector<uint8_t> read_western_font(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary | std::ios::ate);
    if (!input) throw std::runtime_error("Could not open the IPL Western font");
    const std::streamoff length = input.tellg();
    if (length < 16 || length > qilin::BootMmio::kWesternFontCapacity)
        throw std::runtime_error("IPL Western font must be a Yay0 file within the 12,544-byte font window");
    std::vector<uint8_t> bytes(static_cast<std::size_t>(length));
    input.seekg(0);
    if (!input.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size())) ||
        std::memcmp(bytes.data(), "Yay0", 4) != 0)
        throw std::runtime_error("Could not read a Yay0 IPL Western font");
    return bytes;
}

int boot(const char* input, const char* western_font_path, unsigned seconds_to_run, unsigned xfb_limit,
         BootInput controls, const char* capture_path, std::span<const ScheduledCapture> captures,
         bool display, bool audio) {
    boot_xfb_limit = xfb_limit;
#if !defined(_WIN32) || !defined(QILIN_BOOT_VULKAN)
    if (display) throw std::runtime_error("The windowed probe requires Windows and Vulkan");
#endif
#ifdef _WIN32
    controls.xinput = controls.xinput || display;
    qilin::BootWindowsAudio audio_output;
    if (audio) {
        boot_mmio.set_audio_sink(&audio_output, [](void* context, std::span<const uint8_t> guest, uint32_t rate) {
            auto& output = *static_cast<qilin::BootWindowsAudio*>(context);
            output.submit(guest, rate);
            if (output.submitted_frames() && !host_audio_frames)
                qilin::rt::log("Queued the first guest PCM buffer at %u Hz", rate);
            if (output.last_error() != MMSYSERR_NOERROR) {
                static bool logged = false;
                if (!logged) qilin::rt::log("Windows PCM output error %u", unsigned(output.last_error()));
                logged = true;
            }
            host_audio_frames = output.submitted_frames();
        });
    }
#else
    if (controls.xinput) throw std::runtime_error("XInput controller support requires Windows");
    if (audio) throw std::runtime_error("Host audio for the boot probe requires Windows");
#endif
    trace_scripted_si = !controls.presses.empty();
    if (controls.xinput || trace_scripted_si) {
        boot_mmio.set_controller_reader(&controls, [](void* context, unsigned port) -> std::optional<qilin::BootPad> {
            auto& source = *static_cast<BootInput*>(context);
            if (port == 0 && !source.presses.empty()) {
                qilin::BootPad pad;
                for (auto& press : source.presses) {
                    if (xfb_copies < press.frame || xfb_copies - press.frame >= press.length) continue;
                    pad.buttons |= press.buttons;
                    if (!press.logged) {
                        qilin::rt::log("Controller %s pressed at XFB %u", press.name, xfb_copies);
                        press.logged = true;
                    }
                }
                return pad;
            }
#ifdef _WIN32
            if (source.xinput) return read_xinput(nullptr, port);
#endif
            return std::nullopt;
        });
    }
    using namespace qilin;
    const auto path = native_path(input);
    const auto western_font = western_font_path ? read_western_font(native_path(western_font_path)) : std::vector<uint8_t>{};
    boot_mmio.set_western_font(western_font);
    std::optional<disc::Disc> image;
    if (path.extension() != ".dol" && path.extension() != ".DOL") {
        auto opened = disc::Disc::open(path);
        if (!opened) {
            std::println(stderr, "{}", opened.error());
            return 1;
        }
        image.emplace(std::move(*opened));
    }
    const auto dol = image ? image->dol().and_then([](const auto& bytes) { return Dol::parse(bytes); }) : Dol::load(path);
    if (!dol) {
        std::println(stderr, "{}", dol.error());
        return 1;
    }
    const auto* build = known_build(dol->sha256);
    if (!build || (image && (image->header().game_id != build->disc_id ||
                            image->header().revision != build->revision || image->header().disc_number != 0))) {
        std::println(stderr, "This probe requires the verified USA revision 0 disc or its main.dol.");
        return 1;
    }
    const rt::Program program{
        {gen::kFunctions, gen::kFunctionCount},
        {gen::kReplaced, gen::kReplacedCount},
        {gen::kWrapped, gen::kWrappedCount}};
    rt::init(program);
    rt::provide(kBootReplacements);
    std::memcpy(rt::guest_ptr(dol->base()), dol->image().data(), dol->image().size());
    if (image) {
        write_disc_boot_info(*image, dol->image_end());
        boot_mmio.set_disc_reader(&*image, read_disc);
    }
    auto cpu = rt::new_cpu();
    BootThreads threads(cpu);
    boot_threads = &threads;
    // Initial architectural settings for a GameCube boot that enters at the DOL.
    cpu.msr = 0x00002032u;
    cpu.hid0 = 0x0011C464u;
    cpu.hid2 = 0xE0000000u;
    boot_mmio.set_dsp_programs({dsp::g_programs, dsp::g_program_count}, [](void*, const char* error) {
        rt::log("Boot graphics: %u draws, %u XFB copies", gx_draws, xfb_copies);
        rt::fatal(nullptr, "DSP: %s", error);
    });
#ifdef QILIN_BOOT_VULKAN
    BootVulkan::Output output;
#ifdef _WIN32
    std::optional<BootWindow> window;
    if (display) {
        window.emplace();
        boot_window = &*window;
        output = window->output();
    }
#endif
    BootVulkan graphics(output);
    capture_renderer = &graphics;
    capture_output = capture_path;
    scheduled_captures = captures;
    boot_mmio.set_efb_depth_reader(&graphics, [](void* context, uint32_t x, uint32_t y) {
        auto& renderer = *static_cast<BootVulkan*>(context);
        const auto depth = renderer.read_efb_depth(x, y);
        gx_submissions = renderer.submissions();
        if (++gx_depth_reads == 1)
            rt::log("GX EFB depth read: %06X at %u,%u after %u draws, %u XFB copies and %u indirect draws",
                    depth, x, y, gx_draws, xfb_copies, gx_indirect);
        return depth;
    });
    struct DrawContext {
        BootVulkan& renderer;
        BootQuad quad;
    } draws{graphics, {}};
    boot_mmio.gx().set_draw_backend(&draws, [](void* context, const BootGx& gx, const BootGx::Draw& draw,
                                              std::span<const uint8_t> vertices, std::span<const uint8_t> mem1) -> const char* {
        auto& [renderer, quad] = *static_cast<DrawContext*>(context);
        if (const auto decoded = decode_boot_quads(gx, draw, vertices, mem1, quad); !decoded)
            return decoded.error();
        try {
            renderer.draw(quad);
            gx_submissions = renderer.submissions();
            if (++gx_draws == 1)
                rt::log("GX Vulkan draw: %u vertices using a %ux%u CMPR texture",
                        unsigned(draw.count), quad.texture.width, quad.texture.height);
            if (!quad.indirect.texture.bytes.empty()) ++gx_indirect;
            else if (!quad.projected_texture.bytes.empty()) ++gx_projected;
            if (quad.invalid_projected_texture && ++gx_invalid_projection == 1) {
                const auto texmatrix = ((gx.cp_state(0x30) >> 12) & 63u) * 4u;
                const auto dual = gx.xf_state(0x1012);
                const auto post = (gx.xf_state(0x1051) & 63u) * 4u;
                rt::log("GX draw %u: non-finite projection, CP/XF indices %08X/%08X, matrix %03X, dual %08X, post %03X",
                        gx_draws, gx.cp_state(0x30), gx.xf_state(0x1018), texmatrix, dual, post);
                for (unsigned row = 0; row < 3; ++row) {
                    const auto field = texmatrix + row * 4u;
                    rt::log("GX texture matrix row %u: %08X %08X %08X %08X", row, gx.xf_state(field),
                            gx.xf_state(field + 1), gx.xf_state(field + 2), gx.xf_state(field + 3));
                }
            }
            if (quad.rgba6 && !gx_logged_rgba6) {
                gx_logged_rgba6 = true;
                rt::log("GX Vulkan RGBA6: draw %u after %u XFB copies, destination alpha %02X",
                        gx_draws, xfb_copies, quad.destination_alpha);
            }
            return nullptr;
        } catch (const std::exception& error) {
            rt::log("%s", error.what());
            return "Vulkan draw submission failed";
        }
    });
    boot_mmio.gx().set_copy_backend(&graphics, [](void* context, const BootGx::EfbCopy& copy, std::span<uint8_t> mem1) -> const char* {
        try {
            auto& renderer = *static_cast<BootVulkan*>(context);
            if (const auto* error = renderer.copy(copy, mem1)) return error;
            record_vulkan_progress(renderer);
            if (!copy.to_xfb) {
                if (++gx_texture_copies <= 2)
                    rt::log("GX Vulkan texture copy: %ux%u to MEM1 %08X after %u draws",
                            copy.width, copy.height, copy.destination, gx_draws);
                return nullptr;
            }
            if (++xfb_copies <= 2)
                rt::log("GX Vulkan copy: %ux%u to XFB %08X after %u draws",
                        copy.width, copy.height, copy.destination, gx_draws);
            for (const auto& request : scheduled_captures) {
                if (request.frame == xfb_copies && !capture_boot_frame(request.path))
                    return "Scheduled XFB capture failed";
            }
            return nullptr;
        } catch (const std::exception& error) {
            rt::log("%s", error.what());
            return "Vulkan submission failed";
        }
    });
#else
    if (capture_path || !captures.empty() || xfb_limit) throw std::runtime_error("XFB capture and limits require the Vulkan boot backend");
#endif
    rt::set_mmio(read_boot_mmio, write_boot_mmio);
    rt::set_idle(dispatch_boot_interrupt);
    rt::set_poll([](rt::Cpu& cpu) {
        rt::g_poll_due.store(false, std::memory_order_relaxed);
        dispatch_boot_interrupt(cpu);
    });
    std::println("{}: entering lifted code at {:08X}.", build->disc_id, dol->entry);
    std::fflush(stdout);
    std::jthread deadline([seconds_to_run](std::stop_token stop) {
        std::condition_variable_any wake;
        std::mutex mutex;
        std::unique_lock lock(mutex);
        using namespace std::chrono;
        const auto deadline = steady_clock::now() + seconds(seconds_to_run);
        // This thread only publishes requests. The active guest thread owns
        // the device models and delivers callbacks at a safe point.
        while (!stop.stop_requested()) {
            wake.wait_until(lock, stop, std::min(deadline, steady_clock::now() + milliseconds(2)),
                            [] { return false; });
            if (stop.stop_requested()) return;
            if (steady_clock::now() >= deadline) {
                boot_deadline_expired.store(true, std::memory_order_relaxed);
                boot_mmio.request_dsp_stop();
                rt::g_poll_due.store(true, std::memory_order_relaxed);
                return;
            }
            rt::g_poll_due.store(true, std::memory_order_relaxed);
        }
    });
    rt::call(cpu, dol->entry);
#ifdef QILIN_BOOT_VULKAN
    capture_boot_frame(capture_output);
#endif
    std::println("The lifted entry point returned.");
    return 0;
}
} // namespace

int main(int argc, char** argv) {
    try {
        const qilin::CommandLine command(argc, argv);
        const auto usage = [] {
            std::println(stderr, "usage: billyhatcher_boot_probe <disc image | main.dol> "
                                 "[--western-font font_western.bin] [--seconds N] [--stop-after-xfb N] "
                                 "[--controller xinput] [--capture-xfb output.ppm] [--capture-at XFB:FILE] "
                                 "[--display window] [--audio on] [--press-at XFB:BUTTON[:FRAMES]]");
            return 2;
        };
        if (command.count() < 2 || command.count() % 2 != 0) return usage();
        const char* font = nullptr;
        const char* capture_path = nullptr;
        std::optional<unsigned> duration;
        unsigned xfb_limit = 0;
        BootInput controls;
        std::vector<ScheduledCapture> captures;
        bool display = false;
        bool audio = false;
        for (int i = 2; i < command.count(); i += 2) {
            const std::string_view option = command.values()[i];
            const std::string_view value = command.values()[i + 1];
            if (option == "--western-font" && !font && !value.empty()) {
                font = command.values()[i + 1];
            } else if ((option == "--seconds" && !duration) || (option == "--stop-after-xfb" && !xfb_limit) ||
                       option == "--press-start-at" || option == "--press-at") {
                const auto colon = value.find(':');
                if (option == "--press-at" && colon == std::string_view::npos) return usage();
                const auto digits = option == "--press-at" ? value.substr(0, colon) : value;
                unsigned number = 0;
                const auto [end, error] = std::from_chars(digits.data(), digits.data() + digits.size(), number);
                if (error != std::errc{} || end != digits.data() + digits.size() || number == 0) return usage();
                if (option == "--seconds") {
                    duration = number;
                } else if (option == "--stop-after-xfb") {
                    xfb_limit = number;
                } else {
                    const auto press = option == "--press-at" ? value.substr(colon + 1) : std::string_view{"Start"};
                    const auto separator = press.find(':');
                    const auto button = press.substr(0, separator);
                    unsigned length = 2;
                    if (separator != std::string_view::npos) {
                        const auto frames = press.substr(separator + 1);
                        const auto [last, code] = std::from_chars(frames.data(), frames.data() + frames.size(), length);
                        if (code != std::errc{} || last != frames.data() + frames.size() || length == 0) return usage();
                    }
                    constexpr std::pair<std::string_view, uint16_t> buttons[]{
                        {"A", 0x0100}, {"B", 0x0200}, {"X", 0x0400}, {"Y", 0x0800}, {"Start", 0x1000},
                        {"Left", 0x0001}, {"Right", 0x0002}, {"Down", 0x0004}, {"Up", 0x0008},
                    };
                    const auto found = std::ranges::find_if(buttons, [button](auto entry) { return entry.first == button; });
                    if (found == std::end(buttons)) return usage();
                    controls.presses.push_back({number, length, found->second, found->first.data()});
                }
            } else if (option == "--capture-at") {
                const auto colon = value.find(':');
                if (colon == std::string_view::npos || colon + 1 == value.size()) return usage();
                unsigned frame = 0;
                const auto [end, error] = std::from_chars(value.data(), value.data() + colon, frame);
                if (error != std::errc{} || end != value.data() + colon || frame == 0) return usage();
                captures.push_back({frame, value.data() + colon + 1});
            } else if (option == "--capture-xfb" && !capture_path && !value.empty()) {
                capture_path = command.values()[i + 1];
            } else if (option == "--controller" && value == "xinput" && !controls.xinput) {
                controls.xinput = true;
            } else if (option == "--display" && value == "window" && !display) {
                display = true;
            } else if (option == "--audio" && value == "on" && !audio) {
                audio = true;
            } else {
                return usage();
            }
        }
        return boot(command.values()[1], font, duration.value_or(20), xfb_limit, controls, capture_path, captures, display, audio);
    } catch (const std::exception& e) {
        std::println(stderr, "{}", e.what());
        return 1;
    }
}
