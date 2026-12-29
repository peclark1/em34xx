// SPDX-License-Identifier: GPL-3.0-or-later
// A machine: CPU, bus, devices and debug state for one terminal model.
// Not thread-safe; the Emulator serialises access to it.
#pragma once

#include "bus/bus.hpp"
#include "cpu/cpu.hpp"
#include "machine/clipboard_paste.hpp"
#include "machine/qcmd_screen.hpp"
#include "machine/display_subtype.hpp"
#include "machine/peripherals.hpp"
#include "machine/twinax_port.hpp"

#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace em34xx {

struct ModelInfo;

struct StopEvent {
    enum class Reason {
        None,         // still running (slice limit reached)
        User,         // stop requested by monitor, gdb or Ctrl-C
        Breakpoint,
        Watchpoint,
        BusFault,     // unexpected access under the "stop" policy
        StepDone,     // requested instruction count executed
        Reset,
    };
    Reason reason = Reason::None;
    uint32_t pc = 0;
    int id = 0;               // breakpoint/watchpoint id
    uint32_t data_address = 0; // watchpoint address
    bool data_write = false;
    std::string detail;
};

const char* stop_reason_name(StopEvent::Reason r);

// Per-unit options that do not change the firmware: the same ROM serves
// several display subtypes and keyboard languages. Models present these to
// the firmware through hardware (monitor sense lines, keyboard ID) once that
// hardware is understood.
struct TerminalOptions {
    // Which of the model's variants to build ("3477-FG"); "" = its first
    // (Model::variant_for).
    std::string variant;
    // The tube a monochrome variant is shown with (Phosphor::id); "" = the
    // variant's first. Only the picture depends on it.
    std::string phosphor;
    std::string keyboard_type = "122";   // see src/input/keyboard_ids.hpp
    std::string keyboard_layout = "us";
    int keyboard_id = -1;                // explicit ID byte override, -1 = from layout
    // Enter F13..F24 as Shift+F1..F12 on the host (122-key keyboards only).
    bool shift_fkeys = true;
    // Host keymap: "pcomm" (default), "positional" or a TOML file
    // (src/input/host_keymap.hpp, docs/keyboard.md).
    std::string keymap = "pcomm";
    // Pointing device on the terminal's second port: "none" or "mouse" (a
    // PS/2 mouse; 3486 family only). Plugged in before power-on.
    std::string pointing_device = "none";
    // Configuration strap byte presented by the model, -1 = derived from the
    // display subtype (3477: register 2000A).
    int straps = -1;
    // Setup EEPROM image file; empty = ephemeral (blank, discarded at exit).
    std::string eeprom_path;
    // Image of the battery-backed RAM; empty = volatile (cleared at power-on).
    std::string nvram_path;
    // Switches the model declares (ModelInfo::options), by id: only those
    // that differ from, or restate, the model's defaults. A switch the model
    // does not have is ignored (Application::configure warns).
    std::map<std::string, bool> switches;
};

struct Breakpoint {
    int id = 0;
    uint32_t address = 0;   // linear
    bool temporary = false;
};

class Machine {
public:
    explicit Machine(const ModelInfo& model);
    ~Machine();

    const ModelInfo& model() const { return model_; }
    Bus& bus() { return bus_; }
    Cpu& cpu() { return *cpu_; }
    const Cpu& cpu() const { return *cpu_; }

    template <class T, class... Args>
    T& add_device(Args&&... args) {
        auto dev = std::make_unique<T>(std::forward<Args>(args)...);
        T& ref = *dev;
        devices_.push_back(std::move(dev));
        return ref;
    }
    const std::vector<std::unique_ptr<Device>>& devices() const { return devices_; }
    Device* find_device(const std::string& name) const;

    void reset();
    // Switch the unit off and on at the next instruction boundary of run():
    // for a device that must restart the firmware from inside an access
    // (reset() there would pull the CPU from under the running instruction).
    void request_power_cycle() { power_cycle_pending_ = true; }
    // How many times reset() ran (the build's own reset included).
    uint64_t reset_count() const { return reset_count_; }
    // Device::flush_nonvolatile on every device (battery RAM, EEPROM).
    bool flush_nonvolatile(std::string& error);

    // Execute up to max_instructions. Stops early on breakpoints,
    // watchpoints, bus faults or when user_stop becomes true. With
    // skip_initial_breakpoint, a breakpoint at the starting PC is ignored so
    // that "continue" from a breakpoint makes progress.
    StopEvent run(uint64_t max_instructions, const std::atomic<bool>& user_stop,
                  bool skip_initial_breakpoint = true);

    // Called before each instruction when set (used by the "trace" command).
    std::function<void(Machine&)> trace_hook;

    // --- breakpoints ---------------------------------------------------
    int add_breakpoint(uint32_t linear, bool temporary = false);
    bool remove_breakpoint(int id);
    bool remove_breakpoint_at(uint32_t linear);
    void clear_breakpoints();
    const std::vector<Breakpoint>& breakpoints() const { return breakpoints_; }

    // --- peripherals ---------------------------------------------------
    void set_options(const TerminalOptions& o) { options_ = o; }
    const TerminalOptions& options() const { return options_; }

    void set_display(DisplaySource* d) {
        display_ = d;
        display_dirty_ = true;
    }
    void set_keyboard(KeyboardSink* k) { keyboard_ = k; }
    // What the tube shows: in colour, or the display's brightness in the
    // colour of a phosphor (render_presented). Set when the machine is
    // built; the phosphor may change while it runs.
    struct Tube {
        bool colour = false;
        uint32_t phosphor = 0xFFFFFFFFu;   // 0xFFRRGGBB
    };
    void set_tube(const Tube& t) {
        tube_ = t;
        display_dirty_ = true;
    }
    const Tube& tube() const { return tube_; }
    // The terminal's pointing device, if one is plugged in.
    void set_pointer(PointerSink* p) { pointer_ = p; }
    PointerSink* pointer() { return pointer_; }
    void set_nvram(NonVolatileStore* n) { nvram_ = n; }
    // Where the machine's sound goes; null = nowhere. Devices hold audio(),
    // which stamps their events with the emulated time and passes them on,
    // so the output can change at any time (under the machine lock). The
    // speaker gate is not passed on: no firmware path is seen to set it.
    void set_sound_output(SoundOutput* s) { audio_.target = s; }
    AudioSink& audio() { return audio_; }
    // What is on the machine's parallel printer port; null = nothing (the
    // status lines then all read low). Devices hold parallel(), as audio().
    void set_parallel_device(ParallelDevice* d) { parallel_.target = d; }
    ParallelDevice* parallel_device() const { return parallel_.target; }
    ParallelDevice& parallel() { return parallel_; }
    NonVolatileStore* nvram() const { return nvram_; }
    // The controller on the machine's line (ModelInfo::line). A host for
    // another kind of line is refused (false; the machine keeps its own).
    bool set_line_host(std::unique_ptr<LineHost> host) {
        if (!host || host->line() != line_) return false;
        stop_paste_for_reset();
        line_host_ = std::move(host);
        return true;
    }
    // Replaces the controller on the line and returns the old one, so the
    // caller can destroy it outside the machine lock. A host for another
    // kind of line is handed back unused.
    std::unique_ptr<LineHost> swap_line_host(std::unique_ptr<LineHost> host) {
        if (host && host->line() == line_) {
            stop_paste_for_reset();
            line_host_.swap(host);
        }
        return host;
    }
    LineHost* line_host() const { return line_host_.get(); }
    LineKind line() const { return line_; }
    // The same as its Twinax interface; null on a machine with another line.
    TwinaxHost* twinax_host() const {
        return line_ == LineKind::Twinax ? static_cast<TwinaxHost*>(line_host_.get()) : nullptr;
    }
    // The same as its coax interface; null on a machine with another line.
    // (A host of the wrong kind is refused by set_line_host; the dynamic
    // check guards the generic "no controller" host.)
    CoaxHost* coax_host() const {
        return line_ == LineKind::Coax ? dynamic_cast<CoaxHost*>(line_host_.get()) : nullptr;
    }

    // The display device's raw frame; present/display_profile.hpp applies
    // the display subtype (render_presented).
    void render(Framebuffer& fb);
    ScreenText screen_text() const;
    void key_event(const HostKeyEvent& ev);
    bool start_paste(ClipboardPaste queue);
    void cancel_paste();
    PasteStatus paste_status() const { return paste_flow_.status(); }
    bool start_qcmd(std::string_view text);
    bool resume_qcmd();
    bool can_resume_qcmd() const;
    std::string qcmd_pause_detail() const;
    void cancel_qcmd();
    void interrupt_qcmd();
    const QcmdQueue& qcmd_queue() const { return qcmd_; }
    // KeyboardSink::terminal_key / set_host_keymap on the model's keyboard;
    // a new keymap is also recorded in options().keymap.
    bool terminal_key(const std::string& function, bool pressed);
    bool set_keymap(const std::string& spec, std::string& error);

    // True once each time the picture may have changed since the last call:
    // a write into the pages the model observes for its display
    // (Bus::observe_writes), a new animation phase, a reset or a new
    // display device. Cheap; the Emulator calls it between slices.
    bool take_display_change();
    // Report the picture as changed at the next take_display_change() (a
    // presentation option such as the display subtype changed).
    void mark_display_changed() { display_dirty_ = true; }

private:
    bool breakpoint_hit(uint32_t pc, int& id);
    uint64_t paste_time_ms() const;
    void tick_paste();
    void tick_qcmd();
    bool qcmd_active() const;
    bool qcmd_dispatching() const;
    bool paste_key(uint32_t hid, bool shift);
    void stop_paste_for_reset();

    const ModelInfo& model_;
    Bus bus_;
    std::unique_ptr<Cpu> cpu_;
    std::vector<std::unique_ptr<Device>> devices_;
    std::vector<Breakpoint> breakpoints_;
    std::vector<uint8_t> bp_bitmap_;   // one bit per linear address
    int next_bp_id_ = 1;

    TerminalOptions options_;
    DisplaySource* display_ = nullptr;
    KeyboardSink* keyboard_ = nullptr;
    PasteFlow paste_flow_;
    QcmdQueue qcmd_;
    QcmdPanel qcmd_before_;
    uint64_t qcmd_tick_due_ = 0;
    // Enter remains outside ClipboardPaste; it is never generated by paste.
    Tube tube_;
    PointerSink* pointer_ = nullptr;
    NonVolatileStore* nvram_ = nullptr;
    LineKind line_;   // the model's (ModelInfo::line)
    std::unique_ptr<LineHost> line_host_;
    bool display_dirty_ = true;
    uint64_t reset_count_ = 0;
    bool power_cycle_pending_ = false;
    uint64_t seen_display_writes_ = 0;
    uint64_t seen_animation_phase_ = 0;
    struct AudioForwarder : AudioSink {
        explicit AudioForwarder(const Machine& m) : machine(m) {}
        const Machine& machine;
        SoundOutput* target = nullptr;
        void send(SoundEvent::Kind kind, unsigned level);
        void tone(bool on, unsigned level) override {
            send(on ? SoundEvent::Kind::ToneOn : SoundEvent::Kind::ToneOff, level);
        }
        void speaker(bool) override {}
        void click(unsigned level) override { send(SoundEvent::Kind::Click, level); }
    } audio_{*this};
    struct ParallelForwarder : ParallelDevice {
        ParallelDevice* target = nullptr;
        void strobe(uint8_t data) override { if (target) target->strobe(data); }
        void init() override { if (target) target->init(); }
        ParallelStatus status() const override { return target ? target->status() : ParallelStatus{}; }
        bool set_condition(PrinterCondition c) override { return target && target->set_condition(c); }
        PrinterCondition condition() const override { return target ? target->condition() : PrinterCondition::Ready; }
    } parallel_;
    PlaceholderDisplay fallback_display_{640, 400};
    LoggingKeyboard fallback_keyboard_;
};

} // namespace em34xx
