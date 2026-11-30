#pragma once

#include "boot_handoff.hpp"
#include "qilin/rt/report.hpp"
#include "qilin/rt/system.hpp"

namespace qilin {

class BootThreads {
    static constexpr uint32_t kSelectThread = 0x801D8A7Cu;
    static constexpr uint32_t kSelectSaveReturn = 0x801D8B80u;
    static constexpr uint32_t kSelectLoadReturn = 0x801D8C88u;
    static constexpr uint32_t kCurrentThread = 0x800000E4u;
    static constexpr uint32_t kReschedule = 0x801D8CA4u;
    static constexpr uint32_t kInterruptEnable = 1u << 15;
    static constexpr uint32_t kSavedPc = 0x198;
    static constexpr uint32_t kSavedMsr = 0x19C;
    static constexpr uint32_t kContextState = 0x1A2;
    static constexpr uint32_t kSavedGqr1 = 0x1A8;
    static constexpr uint32_t kContextBytes = 0x2C8;
    static constexpr uint32_t kExitThread = 0x801D8EBCu;

    struct Resume {
        uint32_t thread;
    };

    struct Selection {
        rt::Cpu* cpu;
        uint32_t from;
    };

    rt::Cpu* active_cpu_;
    rt::Cpu hardware_;
    BootHandoff handoff_;
    static inline thread_local const Selection* selection_ = nullptr;

    static void copy_hardware(rt::Cpu& target, const rt::Cpu& source) {
        target.dec_value = source.dec_value;
        target.dec_written_at = source.dec_written_at;
        target.hid0 = source.hid0;
        target.hid2 = source.hid2;
        target.l2cr = source.l2cr;
        target.mmcr0 = source.mmcr0;
        target.gqr[0] = source.gqr[0];
        target.reserved = 0;
        for (unsigned i = 0; i < 4; ++i) target.pmc[i] = source.pmc[i];
    }

    static bool in_mem1(uint32_t address, uint32_t size) {
        return address - 0x80000000u <= 0x01800000u - size;
    }

    void start(uint32_t context) {
        if (rt::peek32(context + kSavedPc) == kSelectSaveReturn)
            rt::fatal(nullptr, "thread %08X has a saved scheduler context without a host stack", context);
        auto cpu = rt::new_cpu();
        active_cpu_ = &cpu;
        rt::set_thread_cpu(&cpu);
        struct ClearReportCpu {
            ~ClearReportCpu() { rt::set_thread_cpu(nullptr); }
        } clear_report_cpu;
        copy_hardware(cpu, hardware_);
        for (unsigned i = 0; i < 32; ++i) cpu.r[i] = rt::peek32(context + i * 4);
        for (unsigned i = 1; i < 8; ++i) cpu.gqr[i] = rt::peek32(context + kSavedGqr1 + (i - 1) * 4);
        cpu.cr = rt::peek32(context + 0x80);
        cpu.lr = rt::peek32(context + 0x84);
        cpu.ctr = rt::peek32(context + 0x88);
        cpu.set_xer(rt::peek32(context + 0x8C));
        cpu.msr = rt::peek32(context + kSavedMsr);
        const auto entry = rt::peek32(context + kSavedPc);
        const auto exit = cpu.lr;
        if (!in_mem1(cpu.r[1], 8) || !in_mem1(entry, 4) || exit != kExitThread)
            rt::fatal(&cpu, "invalid new boot thread %08X (entry %08X, exit %08X)", context, entry, exit);
        rt::call(cpu, entry);
        rt::call(cpu, exit);
        rt::fatal(&cpu, "OSExitThread returned from boot thread %08X", context);
    }

public:
    explicit BootThreads(rt::Cpu& main_cpu) : active_cpu_(&main_cpu) {}

    void reschedule_after_interrupt(rt::Cpu& cpu, uint32_t interrupt_stack) {
        // If SelectThread is already idle, it will see the runnable queue
        // when the handler returns. No nested scheduler call is needed.
        if (!rt::peek32(kCurrentThread)) return;
        auto interrupted = cpu;
        cpu.msr &= ~kInterruptEnable;
        cpu.r[1] = interrupt_stack;
        rt::poke32(cpu.r[1], interrupted.r[1]);
        cpu.lr = 0;
        // Use the active CPU and host stack so SelectThread can park it and
        // the interrupted lifted function can resume with its locals intact.
        rt::call(cpu, kReschedule);
        copy_hardware(interrupted, cpu);
        cpu = interrupted;
    }

    void select(rt::Cpu& cpu) {
        const Selection local{&cpu, rt::peek32(kCurrentThread)};
        const auto* previous = selection_;
        selection_ = &local;
        struct RestoreSelection {
            const Selection* previous;
            ~RestoreSelection() { selection_ = previous; }
        } restore_selection{previous};
        const auto saved = cpu;
        try {
            rt::wrapped(kSelectThread)(cpu);
        } catch (const Resume& resume) {
            if (resume.thread != local.from || cpu.r[1] == 0)
                rt::fatal(&cpu, "host stack resumed for unexpected boot thread %08X", resume.thread);
            // This is the SDK's nonzero return from OSSaveContext inside SelectThread.
            // The SDK then returns zero from SelectThread to its caller.
            cpu = saved;
            copy_hardware(cpu, hardware_);
            cpu.r[3] = 0;
            cpu.cr = (cpu.cr & 0x0FFFFFFFu) | ((4u | cpu.xer_so) << 28);
        }
    }

    void load(rt::Cpu& cpu) {
        const auto target = cpu.r[3];
        if (&cpu != active_cpu_ || !selection_ || selection_->cpu != &cpu ||
            cpu.lr != kSelectLoadReturn || !in_mem1(selection_->from, kContextBytes) ||
            !in_mem1(target, kContextBytes) || rt::peek32(kCurrentThread) != target ||
            (rt::peek16(target + kContextState) & 2u))
            rt::fatal(&cpu, "unsupported context restore %08X from %08X", target, cpu.lr);

        if (target == selection_->from) throw Resume{target};
        hardware_ = cpu;
        if (!handoff_.switch_to(selection_->from, target, [this, target] { start(target); }))
            rt::fatal(&cpu, "the SDK selected a finished boot thread %08X", target);
        active_cpu_ = &cpu;
        if (rt::peek32(selection_->from + kSavedPc) != kSelectSaveReturn)
            rt::fatal(&cpu, "boot thread %08X has no saved SelectThread return", selection_->from);
        throw Resume{selection_->from};
    }
};

} // namespace qilin
