#include <shared/system.h>
#include "BeebThread.h"
#include <shared/log.h>
#include <shared/debug.h>
#include "MessageQueue.h"
#include <beeb/OutputData.h>
#include <beeb/BBCMicro.h>
#include <beeb/video.h>
#include <beeb/sound.h>
#include <stdlib.h>
#include <beeb/DiscImage.h>
#include <beeb/MMFS.h>
#include <vector>
#include "BeebState.h"
#include "BeebWindows.h"
#include "b2.h"
#include <beeb/TVOutput.h>
#include "misc.h"
#include "Messages.h"
#include <beeb/Trace.h>
#include "keys.h"
#include <string.h>
#include <inttypes.h>
#include "Remapper.h"
#include "conf.h"
#include <math.h>
#include "WriteVideoJob.h"
#include "BeebWindow.h"
#include <Remotery.h>
#include "GenerateThumbnailJob.h"
#include "VideoWriter.h"
#include "BeebLinkHTTPHandler.h"
#include <shared/system_specific.h>
#include "profiler.h"
#include <system_error>
#include <shared/strings.h>
#include <shared/metrics.h>

#include <shared/enum_def.h>
#include "BeebThread.inl"
#include <shared/enum_end.h>

#include <shared/enum_decl.h>
#include "BeebThread_private.inl"
#include <shared/enum_end.h>

#include <shared/enum_def.h>
#include "BeebThread_private.inl"
#include <shared/enum_end.h>

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

// Number of 2MHz cycles the emulated BBC will run for, flat out.
static const CycleCount RUN_CYCLES = {CYCLES_PER_SECOND / 1000};

// ~1MByte
static constexpr size_t NUM_VIDEO_UNITS = 262144;
static constexpr size_t NUM_AUDIO_UNITS = NUM_VIDEO_UNITS / 2; //(1<<SOUND_CLOCK_SHIFT);

// When recording, how often to save a state.
static const CycleCount TIMELINE_SAVE_STATE_FREQUENCY_CYCLES = {CYCLES_PER_SECOND};

// Set if the m_leds value was actually updated since the last read. (If not
// updated, reuse last value.)
static constexpr uint32_t LEDS_UPDATED = (uint32_t)1 << 31;

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

static std::atomic<uint64_t> g_next_uid{1};

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

#ifdef _DEBUG
#define LOGGING 0
#define LOGGING_FREQUENCY_SECONDS (1.)
#endif

#if LOGGING
LOG_DEFINE(ATH, "audio", "AUTHRD", &log_printer_stdout_and_debugger);
#endif

// This is a dummy log. It's never used for printing, only for
// initialising each BeebThread's log. Since it's a global, it gets an
// entry in the global table, so it can interact with the command line
// options.
LOG_TAGGED_DEFINE(BTHREAD, "beeb", "", &log_printer_stdout_and_debugger, false);

LOG_DEFINE(REPLAY, "REPLAY ", &log_printer_stderr_and_debugger, false);

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

static const float VOLUMES_TABLE[] = {
    0.00000f,
    0.03981f,
    0.05012f,
    0.06310f,
    0.07943f,
    0.10000f,
    0.12589f,
    0.15849f,
    0.19953f,
    0.25119f,
    0.31623f,
    0.39811f,
    0.50119f,
    0.63096f,
    0.79433f,
    1.00000f,
};

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

bool OSWORD0Callback::ThreadIsStillRelevant() const {
    return true;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

bool OSWRCHCallback::ThreadIsPersistent() const {
    return false;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

bool OSWRCHCallback::ThreadIsStillRelevant() const {
    return true;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

void OSWRCHCallback::ThreadCallbackWasRemoved(bool success) {
    (void)success;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

void BRKCallback::ThreadCallbackWasRemoved(bool success) {
    (void)success;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

// Some operations have an optional timeout. To deal with this, create shared_ptr<CompletionFun>, with the completion fun in it. (This is to share between whatever invokes the completion on non-timeout, and the CompletionTimeout.)
//
// Use ThreadAddCompletionTimeout to add the entry to the list.
//
// Use CallCompletionFun to call the shared completion fun for the non-timeout case. CallCompletionFun is a one-time thing; it will reset the callback, meaning future CallCompletionFun calls for that callback are no-ops.
//
// So, if the timeout already elapsed, CallCompletionFun will do nothing; or, if the timeout hasn't already elapsed, CallCompletionFun will call the callback (as required), and reset it so that the timeout's call will do nothing.
//
// Completino timeouts are not retained across ThreadReplaceBeeb calls; any timeouts will have their function called with failure in that case. So, ideally, whatever handles the non-timeout case won't have to also handle the ThreadReplaceBeeb case.
struct CompletionTimeout {
    CycleCount absolute_cycles = {};
    std::shared_ptr<BeebThread::Message::CompletionFun> shared_completion_fun;
    double relative_seconds = 0.; //for reference, for the failure message
};

struct BeebThread::ThreadState {
    bool stop = false;
    bool is_main_thread_ready = false;

    // For the benefit of callbacks that have a ThreadState * as their context.
    BeebThread *beeb_thread = nullptr;
    const CycleCount *num_executed_cycles = nullptr;
    CycleCount next_stop_cycles = {0};

    BBCMicro *beeb = nullptr;
    BeebLoadedConfig current_config;
#if BBCMICRO_TRACE
    BeebThreadTraceState trace_state = BeebThreadTraceState_None;
    CycleCount trace_start_cycles = {0};
    TraceConditions trace_conditions;
    size_t trace_max_num_bytes = 0;
#endif
    bool boot = false;
    BeebMetaKeyState fake_shift_state = BeebMetaKeyState_Any;

    // only applicable when Electron.
    BeebMetaKeyState fake_ctrl_state = BeebMetaKeyState_Any;
    BeebMetaKeyState fake_func_state = BeebMetaKeyState_Any;

    BeebThreadTimelineMode timeline_mode = BeebThreadTimelineMode_None;

    // The timeline end event's message pointer is always null.
    TimelineEvent timeline_end_event = {};
    std::vector<TimelineEventList> timeline_event_lists;
    std::shared_ptr<BeebState> timeline_replay_old_state;
    size_t timeline_replay_list_index = 0;
    size_t timeline_replay_list_event_index = 0;
    CycleCount timeline_replay_time_cycle_count = {0};
    size_t total_num_events = 0;

    bool copy_basic = false;
    std::function<void(std::vector<uint8_t>)> copy_stop_fun;
    std::vector<uint8_t> copy_data;

    //    Message::CompletionFun reset_completion_fun;
    //    CycleCount reset_timeout_cycles = {0};

    std::shared_ptr<Message::CompletionFun> paste_completion_fun;
    uint32_t paste_flags = 0;

    std::unique_ptr<BeebLinkHTTPHandler> beeblink_handler;

    int mouse_total_dx = 0;
    int mouse_total_dy = 0;

    std::vector<std::shared_ptr<OSWORD0Callback>> osword_0_callbacks;
    std::vector<std::shared_ptr<OSWRCHCallback>> oswrch_callbacks;
    std::vector<std::shared_ptr<BRKCallback>> brk_callbacks;
    std::vector<CompletionTimeout> completion_timeouts;
    bool update_callbacks = false;

    Log log{"BEEB  ", LOG(BTHREAD)};
    Messages msgs;
};

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

static const size_t LOW_PASS_FILTER_ORDER = 3;

struct BeebThread::AudioThreadData {
    uint64_t sound_freq;
    Remapper remapper;
    uint64_t num_consumed_sound_units = 0;
    float bbc_sound_scale = 1.f;
    float disc_sound_scale = 1.f;
    std::vector<AudioCallbackRecord> records;
    size_t record0_index = 0;
    uint64_t sound_buffer_size_samples = 0;
    float last_filtered_sample = 0.f;
    std::atomic<bool> low_pass_filter = true;
    std::atomic<int> low_pass_filter_cutoff_hz{8000};
    float fs[LOW_PASS_FILTER_ORDER] = {};

#if LOGGING
    volatile uint64_t num_executed_cycles = 0;
    uint64_t last_print_ticks = 0;
#endif

    AudioThreadData(uint64_t sound_freq, uint64_t sound_buffer_size_samples, size_t max_num_records);
};

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

BeebThread::AudioThreadData::AudioThreadData(uint64_t sound_freq_,
                                             uint64_t sound_buffer_size_samples_,
                                             size_t max_num_records)
    : sound_freq(sound_freq_)
    , remapper(sound_freq, SOUND_CLOCK_HZ)
    , sound_buffer_size_samples(sound_buffer_size_samples_) {
    this->records.resize(max_num_records);
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

BeebThread::Message::~Message() = default;

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

void BeebThread::Message::CallCompletionFunSuccess(CompletionFun &&completion_fun) {
    if (!!completion_fun) {
        completion_fun(BeebThreadCompletionFunResult_Success, nullptr);
        completion_fun = nullptr;
    }
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

void BeebThread::Message::CallCompletionFunFailure(CompletionFun &&completion_fun, BeebThreadCompletionFunResult result, const char *text) {
    ASSERT(result != BeebThreadCompletionFunResult_Success);
    if (!!completion_fun) {
        completion_fun(result, text);
        completion_fun = nullptr;
    }
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

void BeebThread::Message::CallCompletionFunSuccess(CompletionFun *completion_fun) {
    if (completion_fun) {
        CallCompletionFunSuccess(std::move(*completion_fun));
    }
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

void BeebThread::Message::CallCompletionFunFailure(CompletionFun *completion_fun, BeebThreadCompletionFunResult result, const char *text) {
    ASSERT(result != BeebThreadCompletionFunResult_Success);
    if (completion_fun) {
        CallCompletionFunFailure(std::move(*completion_fun), result, text);
    }
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

bool BeebThread::Message::ThreadPrepare(std::shared_ptr<Message> *ptr,
                                        CompletionFun *completion_fun,
                                        ThreadState *ts) {
    (void)ptr, (void)completion_fun, (void)ts;

    return true;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

void BeebThread::Message::ThreadHandle(CompletionFun *completion_fun,
                                       ThreadState *ts) const {
    (void)completion_fun, (void)ts;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

bool BeebThread::Message::PrepareUnlessReplayingOrHalted(std::shared_ptr<Message> *ptr,
                                                         CompletionFun *completion_fun,
                                                         ThreadState *ts) {
    if (!PrepareUnlessReplaying(ptr, completion_fun, ts)) {
        return false;
    }

#if BBCMICRO_DEBUGGER
    if (ts->beeb) {
        if (ts->beeb->DebugGetHaltReason() != BBCMicroHaltReason_None) {
            CallCompletionFunFailure(std::move(*completion_fun), BeebThreadCompletionFunResult_NotValidWhenHalted, nullptr);
            return false;
        }
    }
#endif

    return true;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

bool BeebThread::Message::PrepareUnlessReplaying(std::shared_ptr<Message> *ptr,
                                                 CompletionFun *completion_fun,
                                                 ThreadState *ts) {
    (void)ptr;

    if (ts->timeline_mode == BeebThreadTimelineMode_Replay) {
        CallCompletionFunFailure(completion_fun, BeebThreadCompletionFunResult_NotValidWhenReplaying, nullptr);
        return false;
    }

    return true;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

bool BeebThread::StopMessage::ThreadPrepare(std::shared_ptr<Message> *ptr,
                                            CompletionFun *completion_fun,
                                            ThreadState *ts) {
    (void)completion_fun;

    ptr->reset();

    ts->stop = true;

    return true;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

BeebThread::KeyMessage::KeyMessage(BeebKey key, bool state)
    : m_key(key)
    , m_state(state) {
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

bool BeebThread::KeyMessage::ThreadPrepare(std::shared_ptr<Message> *ptr,
                                           CompletionFun *completion_fun,
                                           ThreadState *ts) {
    if (!PrepareUnlessReplayingOrHalted(ptr, completion_fun, ts)) {
        return false;
    }

    if (ts->beeb_thread->m_real_key_states.GetState(m_key) == m_state) {
        // not an error - just don't duplicate events when the key is held.
        ptr->reset();
        return true;
    }

    return true;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

void BeebThread::KeyMessage::ThreadHandle(CompletionFun *completion_fun,
                                          ThreadState *ts) const {
    (void)completion_fun;

    ts->beeb_thread->ThreadSetKeyState(ts, m_key, m_state);
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

BeebThread::KeySymMessage::KeySymMessage(BeebKeySym key_sym, bool state)
    : m_state(state)
    , m_key_combos(GetKeySymKeyCombosForKeySym(key_sym)) {
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

bool BeebThread::KeySymMessage::ThreadPrepare(std::shared_ptr<Message> *ptr,
                                              CompletionFun *completion_fun,
                                              ThreadState *ts) {
    if (!PrepareUnlessReplayingOrHalted(ptr, completion_fun, ts)) {
        return false;
    }

    BBCMicroTypeID type_id = ts->beeb->GetTypeID();
    const KeyCombo *combo = GetKeyComboForType(m_key_combos, type_id);

    if (combo->key == BeebKey_None) {
        return false;
    }

    if (ts->beeb_thread->m_real_key_states.GetState(combo->key) == m_state && ts->fake_shift_state == combo->shift_state) {
        // not an error - just don't duplicate events when the key is held.
        ptr->reset();
        return true;
    }

    return true;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

void BeebThread::KeySymMessage::ThreadHandle(CompletionFun *completion_fun,
                                             ThreadState *ts) const {
    (void)completion_fun;

    BBCMicroTypeID type_id = ts->beeb->GetTypeID();
    const KeyCombo *combo = GetKeyComboForType(m_key_combos, type_id);

    ts->beeb_thread->ThreadSetFakeMetaKeyStates(ts, combo->shift_state, combo->ctrl_state, combo->func_state);
    ts->beeb_thread->ThreadSetKeyState(ts, combo->key, m_state);
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

bool BeebThread::AllKeysUpMessage::ThreadPrepare(std::shared_ptr<Message> *ptr,
                                                 CompletionFun *completion_fun,
                                                 ThreadState *ts) {
    if (!PrepareUnlessReplayingOrHalted(ptr, completion_fun, ts)) {
        return false;
    }

    // If fake shift on, don't unpress shift, because that'll happen in due
    // course anyway.
    m_shift_up = ts->fake_shift_state != BeebMetaKeyState_On;

    return true;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

void BeebThread::AllKeysUpMessage::ThreadHandle(CompletionFun *completion_fun,
                                                ThreadState *ts) const {
    (void)completion_fun;

    for (uint8_t i = 0; i < 0x80; ++i) {
        bool up = true;
        if ((i & 0x70) == 0) {
            if (i == BeebKey_Shift) {
                up = m_shift_up;
            } else if (i == BeebKey_Ctrl) {
                up = true;
            } else {
                // Leave keylinks alone.
                up = false;
            }
        }

        if (up) {
            ts->beeb_thread->ThreadSetKeyState(ts, (BeebKey)i, false);
        }
    }
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

BeebThread::JoystickButtonMessage::JoystickButtonMessage(uint8_t index, bool state)
    : m_index(index)
    , m_state(state) {
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

bool BeebThread::JoystickButtonMessage::ThreadPrepare(std::shared_ptr<Message> *ptr,
                                                      CompletionFun *completion_fun,
                                                      ThreadState *ts) {
    if (!this->PrepareUnlessReplayingOrHalted(ptr, completion_fun, ts)) {
        return false;
    }

    if (!HasADC(ts->beeb->GetTypeID())) {
        // just ignore if this system has no ADC.
        ptr->reset();
        return true;
    }

    return true;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

void BeebThread::JoystickButtonMessage::ThreadHandle(CompletionFun *completion_fun,
                                                     ThreadState *ts) const {
    (void)completion_fun;

    ts->beeb->SetJoystickButtonState(m_index, m_state);
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

BeebThread::AnalogueChannelMessage::AnalogueChannelMessage(uint8_t index, uint16_t value)
    : m_index(index)
    , m_value(value) {
    ASSERT(m_index >= 0 && m_index < 4);
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

bool BeebThread::AnalogueChannelMessage::ThreadPrepare(std::shared_ptr<Message> *ptr,
                                                       CompletionFun *completion_fun,
                                                       ThreadState *ts) {
    if (!this->PrepareUnlessReplayingOrHalted(ptr, completion_fun, ts)) {
        return false;
    }

    if (!HasADC(ts->beeb->GetTypeID())) {
        // just ignore if this system has no ADC.
        ptr->reset();
        return true;
    }

    uint16_t value = ts->beeb->GetAnalogueChannel(m_index);
    if (value == m_value) {
        // not an error - just don't duplicate events when the value is the
        // same.
        ptr->reset();
        return true;
    }

    return true;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

void BeebThread::AnalogueChannelMessage::ThreadHandle(CompletionFun *completion_fun,
                                                      ThreadState *ts) const {
    (void)completion_fun;

    ts->beeb->SetAnalogueChannel(m_index, m_value);
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

BeebThread::DigitalJoystickStateMessage::DigitalJoystickStateMessage(uint8_t index, BBCMicroState::DigitalJoystickInput state)
    : m_index(index)
    , m_state(state) {
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

bool BeebThread::DigitalJoystickStateMessage::ThreadPrepare(std::shared_ptr<Message> *ptr,
                                                            CompletionFun *completion_fun,
                                                            ThreadState *ts) {
    if (!this->PrepareUnlessReplayingOrHalted(ptr, completion_fun, ts)) {
        return false;
    }

    BBCMicroState::DigitalJoystickInput state = ts->beeb->GetDigitalJoystickState(m_index);
    if (state.value == m_state.value) {
        // not an error - just don't duplicate events if the state didn't actually change.
        ptr->reset();
        return true;
    }

    return true;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

void BeebThread::DigitalJoystickStateMessage::ThreadHandle(CompletionFun *completion_fun,
                                                           ThreadState *ts) const {
    (void)completion_fun;

    ts->beeb->SetDigitalJoystickState(m_index, m_state);
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

BeebThread::HardResetMessage::HardResetMessage(uint32_t flags, double osword_0_timeout_seconds)
    : m_flags(flags)
    , m_osword_0_timeout_seconds(osword_0_timeout_seconds) {
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

bool BeebThread::HardResetMessage::ThreadPrepare(std::shared_ptr<Message> *ptr,
                                                 CompletionFun *completion_fun,
                                                 ThreadState *ts) {
    if (!PrepareUnlessReplayingOrHalted(ptr, completion_fun, ts)) {
        return false;
    }

    return true;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

class CallSharedCompletionFunOSWORD0Callback : public ::OSWORD0Callback {
  public:
    CallSharedCompletionFunOSWORD0Callback(std::shared_ptr<BeebThread::Message::CompletionFun> completion_fun, bool call_if_execing)
        : m_completion_fun(std::move(completion_fun))
        , m_call_if_execing(call_if_execing) {
        ASSERT(!!m_completion_fun);
    }

    bool ThreadIsStillRelevant() const override {
        // if the completion fun got called, no need to keepu this callback around.
        return !!*m_completion_fun;
    }

    bool ThreadOnOSWORD0(BeebThread *beeb_thread, bool execing) override {
        (void)beeb_thread;

        if (!execing || m_call_if_execing) {
            BeebThread::Message::CallCompletionFunSuccess(std::move(*m_completion_fun));

            return false;
        } else {
            return true;
        }
    }

  protected:
  private:
    std::shared_ptr<BeebThread::Message::CompletionFun> m_completion_fun;
    bool m_call_if_execing = false;
};

void BeebThread::HardResetMessage::HardReset(CompletionFun *completion_fun,
                                             ThreadState *ts,
                                             const BeebLoadedConfig &loaded_config,
                                             const std::vector<uint8_t> &nvram_contents) const {
    uint32_t replace_flags = BeebThreadReplaceFlag_KeepCurrentDiscs | BeebThreadReplaceFlag_IsReset;

    if (m_flags & BeebThreadHardResetFlag_Boot) {
        replace_flags |= BeebThreadReplaceFlag_Autoboot;
    }

    if (ts->timeline_mode != BeebThreadTimelineMode_Replay) {
        replace_flags |= BeebThreadReplaceFlag_ResetKeyState;
    }

    ts->current_config = loaded_config;

    tm now = GetLocalTimeNow();

    CycleCount num_cycles = {0};
    if (ts->num_executed_cycles) {
        num_cycles = *ts->num_executed_cycles;
    }

    if (ts->current_config.config.beeblink) {
        if (!ts->beeblink_handler) {
            std::string sender_id = strprintf("%" PRIu64, ts->beeb_thread->m_uid);
            ts->beeblink_handler = std::make_unique<BeebLinkHTTPHandler>(ts->beeb_thread,
                                                                         std::move(sender_id),
                                                                         ts->beeb_thread->m_message_list);

            if (!ts->beeblink_handler->Init(&ts->msgs)) {
                // Ugh. Just give up.
                ts->beeblink_handler.reset();
            }
        }

    } else {
        ts->beeblink_handler.reset();
    }

    if (!!ts->beeblink_handler) {
        ts->beeblink_handler->Reset();
    }

    uint32_t init_flags = 0;
    uint32_t type_flags = 0;
    if (ts->current_config.config.video_nula) {
        init_flags |= BBCMicroInitFlag_VideoNuLA;
    }

    if (ts->current_config.config.ext_mem) {
        init_flags |= BBCMicroInitFlag_ExtMem;
    }

    if (ts->beeb_thread->m_power_on_tone) {
        init_flags |= BBCMicroInitFlag_PowerOnTone;
    }

    if (ts->current_config.config.adji) {
        init_flags |= BBCMicroInitFlag_ADJI;
        init_flags |= (uint8_t)((ts->current_config.config.adji_dip_switches & 3) << BBCMicroInitFlag_ADJIDIPSwitchesShift);
    }

    if (ts->current_config.config.mouse) {
        init_flags |= BBCMicroInitFlag_Mouse;
    }

    if (ts->current_config.config.rom_board) {
        type_flags |= BBCMicroTypeFlag_ROMBoard;
    }

    if (HasSerial(ts->current_config.config.type_id) || ts->current_config.config.serial) {
        init_flags |= BBCMicroInitFlag_Serial;
    }

    if (ts->current_config.config.scsi) {
        init_flags |= BBCMicroInitFlag_SCSI;
    }

    if (ts->current_config.config.mmfs_enabled) {
        init_flags |= BBCMicroInitFlag_MMFS;
        if (ts->current_config.config.mmfs_config.debug) {
            init_flags |= BBCMicroInitFlag_MMFSDebug;
        }
    }

#if BBCMICRO_DEBUGGER
    if (ts->current_config.config.extra_debugging_hardware) {
        init_flags |= BBCMicroInitFlag_ExtraDebuggingHardware;
    }
#endif

    BBCMicroParasiteType parasite_type = ts->current_config.config.parasite_type;
    if (IsExternalParasite(ts->current_config.config.type_id, parasite_type)) {
        if (!ts->current_config.arguments.external_parasite_enabled.value_or(true)) {
            parasite_type = BBCMicroParasiteType_None;
        }
    }

    ROMType rom_types[16];
    for (uint8_t i = 0; i < 16; ++i) {
        rom_types[i] = ts->current_config.config.roms[i].type;
    }
    auto beeb = std::make_unique<BBCMicro>(CreateBBCMicroType(ts->current_config.config.type_id, rom_types, type_flags),
                                           ts->current_config.config.disc_interface,
                                           parasite_type,
                                           nvram_contents,
                                           &now,
                                           init_flags,
                                           ts->beeblink_handler.get(),
                                           nullptr,
                                           ts->current_config.hard_disk_images,
                                           ts->current_config.config.mmfs_config.image_path,
                                           num_cycles);

    beeb->SetOSROM(ts->current_config.os);

    for (uint8_t i = 0; i < 16; ++i) {
        if (ts->current_config.config.roms[i].writeable) {
            if (!!ts->current_config.roms[i]) {
                beeb->SetSidewaysRAM(i, ts->current_config.roms[i]);
            } else {
                beeb->SetSidewaysRAM(i, nullptr);
            }
        } else {
            if (!!ts->current_config.roms[i]) {
                beeb->SetSidewaysROM(i, ts->current_config.roms[i], ts->current_config.config.roms[i].type);
            } else {
                beeb->SetSidewaysROM(i, nullptr, ROMType_16KB);
            }
        }
    }

    if (ts->current_config.config.parasite_type != BBCMicroParasiteType_None) {
        beeb->SetParasiteOS(ts->current_config.parasite_os);
    }

#if BBCMICRO_DEBUGGER
    // The cursor override mode is part of the state, so if there's no override,
    // leave the existing value be, rather than setting None specifically.
    if (ts->beeb_thread->m_crtc_cursor_override_mode.has_value()) {
        beeb->SetCRTCCursorOverrideMode(*ts->beeb_thread->m_crtc_cursor_override_mode);
    }
#endif

    ts->beeb_thread->ThreadReplaceBeeb(ts, std::move(beeb), replace_flags);

    ts->beeb_thread->m_config = ts->current_config.config;
    ts->beeb_thread->m_config_arguments = ts->current_config.arguments;

#if BBCMICRO_DEBUGGER
    if (m_flags & BeebThreadHardResetFlag_Run) {
        ts->beeb->DebugRun();
    }
#endif

    if (m_flags & BeebThreadHardResetFlag_WaitForOSWORD0) {
        // The completion_fun will be null at least if replaying - no point doing any of this stuff then.
        if (!!*completion_fun) {
            auto &&shared_completion_fun = std::make_shared<CompletionFun>(std::move(*completion_fun));
            *completion_fun = nullptr;

            // policy for this case: if *EXECing, don't call the completion function.
            ts->beeb_thread->ThreadAddOSWORD0Callback(ts, std::make_shared<CallSharedCompletionFunOSWORD0Callback>(shared_completion_fun, false));

            if (m_osword_0_timeout_seconds > 0.) {
                ts->beeb_thread->ThreadAddCompletionTimeout(ts, shared_completion_fun, m_osword_0_timeout_seconds);
            }
        }
    }
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

BeebThread::HardResetAndChangeConfigMessage::HardResetAndChangeConfigMessage(BeebLoadedConfig loaded_config,
                                                                             uint32_t flags,
                                                                             double osword_0_timeout_seconds)
    : HardResetMessage(flags, osword_0_timeout_seconds)
    , m_loaded_config(std::move(loaded_config))
    , m_nvram_contents(m_loaded_config.config.nvram) {
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

bool BeebThread::HardResetAndChangeConfigMessage::ThreadPrepare(std::shared_ptr<Message> *ptr,
                                                                CompletionFun *completion_fun,
                                                                ThreadState *ts) {
    return PrepareUnlessReplayingOrHalted(ptr, completion_fun, ts);
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

void BeebThread::HardResetAndChangeConfigMessage::ThreadHandle(CompletionFun *completion_fun,
                                                               ThreadState *ts) const {
    (void)completion_fun;

    this->HardReset(completion_fun, ts, m_loaded_config, m_nvram_contents);
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

BeebThread::HardResetAndReloadConfigMessage::HardResetAndReloadConfigMessage(uint32_t flags,
                                                                             double osword_0_timeout_seconds)
    : HardResetMessage(flags, osword_0_timeout_seconds) {
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

bool BeebThread::HardResetAndReloadConfigMessage::ThreadPrepare(std::shared_ptr<Message> *ptr,
                                                                CompletionFun *completion_fun,
                                                                ThreadState *ts) {
    if (!PrepareUnlessReplayingOrHalted(ptr, completion_fun, ts)) {
        return false;
    }

    BeebLoadedConfig reloaded_config;
    if (!BeebLoadedConfig::Load(&reloaded_config, ts->current_config.config, ts->current_config.arguments, ts->msgs)) {
        return false;
    }

    reloaded_config.ReuseROMs(ts->current_config);

    *ptr = std::make_shared<HardResetAndChangeConfigMessage>(std::move(reloaded_config),
                                                             m_flags);
    return true;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

void BeebThread::HardResetAndReloadConfigMessage::ThreadHandle(CompletionFun *completion_fun,
                                                               ThreadState *ts) const {
    (void)completion_fun, (void)ts;

    // should never happen - ThreadPrepare replaces this with a
    // HardResetAndChangeConfigMessage.
    ASSERT(false);
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

BeebThread::SetSpeedLimitedMessage::SetSpeedLimitedMessage(bool limited)
    : m_limited(limited) {
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

bool BeebThread::SetSpeedLimitedMessage::ThreadPrepare(std::shared_ptr<Message> *ptr,
                                                       CompletionFun *completion_fun,
                                                       ThreadState *ts) {
    (void)ptr, (void)completion_fun, (void)ts;

    ts->beeb_thread->m_is_speed_limited.store(m_limited, std::memory_order_release);

    ptr->reset();
    return true;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

BeebThread::SetSpeedScaleMessage::SetSpeedScaleMessage(float scale)
    : m_scale(scale) {
    //ASSERT(m_scale>=0.0&&m_scale<=1.0);
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

bool BeebThread::SetSpeedScaleMessage::ThreadPrepare(std::shared_ptr<Message> *ptr,
                                                     CompletionFun *completion_fun,
                                                     ThreadState *ts) {
    (void)completion_fun, (void)ts;

    ts->beeb_thread->m_speed_scale.store(m_scale, std::memory_order_release);

    {
        AudioDeviceLock lock(ts->beeb_thread->m_sound_device_id);

        // This resets the error, but I'm really not bothered.
        ts->beeb_thread->m_audio_thread_data->remapper = Remapper(ts->beeb_thread->m_audio_thread_data->sound_freq,
                                                                  (uint64_t)(SOUND_CLOCK_HZ * m_scale));
    }

    ptr->reset();
    return true;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

BeebThread::LoadDiscMessage::LoadDiscMessage(int drive,
                                             std::shared_ptr<DiscImage> disc_image,
                                             bool verbose)
    : m_drive(drive)
    , m_disc_image(std::move(disc_image))
    , m_verbose(verbose) {
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

bool BeebThread::LoadDiscMessage::ThreadPrepare(std::shared_ptr<Message> *ptr,
                                                CompletionFun *completion_fun,
                                                ThreadState *ts) {
    if (!PrepareUnlessReplayingOrHalted(ptr, completion_fun, ts)) {
        return false;
    }

    if (m_verbose) {
        if (!m_disc_image) {
            ts->msgs.i.f("Drive %d: empty\n", m_drive);
        } else {
            ts->msgs.i.f("Drive %d: %s\n", m_drive, m_disc_image->GetName().c_str());

            std::string hash = m_disc_image->GetHash();
            if (!hash.empty()) {
                ts->msgs.i.f("(Hash: %s)\n", hash.c_str());
            }
        }
    }

    if (m_disc_image->CanClone()) {
        // OK - can record this message as-is.
    } else {
        // Not recordable.
        if (ts->timeline_mode == BeebThreadTimelineMode_Record) {
            ts->msgs.e.f("Can't load this type of disc image while recording\n");
            ts->msgs.i.f("(%s: %s)\n",
                         m_disc_image->GetLoadMethod().c_str(),
                         m_disc_image->GetName().c_str());
            ptr->reset();
            return false;
        }

        ASSERT(ts->timeline_mode == BeebThreadTimelineMode_None);

        // This doesn't move the disc image pointer, because it can't.
        //
        // (There's only supposed to be one owning DiscImage pointer at a time,
        // but there's no enforcing this, and it doesn't matter here anyway,
        // because *this will be destroyed soon enough.)
        ts->beeb_thread->ThreadSetDiscImage(ts, m_drive, m_disc_image);
        ptr->reset();
    }

    return true;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

void BeebThread::LoadDiscMessage::ThreadHandle(CompletionFun *completion_fun,
                                               ThreadState *ts) const {
    (void)completion_fun;

    ASSERT(m_disc_image->CanClone());
    ts->beeb_thread->ThreadSetDiscImage(ts, m_drive, m_disc_image->Clone());
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

BeebThread::EjectDiscMessage::EjectDiscMessage(int drive)
    : m_drive(drive) {
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

void BeebThread::EjectDiscMessage::ThreadHandle(CompletionFun *completion_fun,
                                                ThreadState *ts) const {
    (void)completion_fun;

    ts->beeb_thread->ThreadSetDiscImage(ts, m_drive, nullptr);
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

#if ENABLE_TAPE
BeebThread::LoadTapeMessage::LoadTapeMessage(std::shared_ptr<const UEFReader> tape)
    : m_tape(std::move(tape)) {
}
#endif

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

#if ENABLE_TAPE
bool BeebThread::LoadTapeMessage::ThreadPrepare(std::shared_ptr<Message> *ptr,
                                                CompletionFun *completion_fun,
                                                ThreadState *ts) {
    if (!PrepareUnlessReplayingOrHalted(ptr, completion_fun, ts)) {
        return false;
    }

    return true;
}
#endif

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

#if ENABLE_TAPE
void BeebThread::LoadTapeMessage::ThreadHandle(CompletionFun *completion_fun,
                                               ThreadState *ts) const {
    ts->beeb_thread->ThreadSetTape(ts, m_tape);
}
#endif

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

#if ENABLE_TAPE
void BeebThread::EjectTapeMessage::ThreadHandle(CompletionFun *completion_fun,
                                                ThreadState *ts) const {
    ts->beeb_thread->ThreadSetTape(ts, nullptr);
}
#endif

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

BeebThread::SetDriveWriteProtectedMessage::SetDriveWriteProtectedMessage(int drive,
                                                                         bool is_write_protected)
    : m_drive(drive)
    , m_is_write_protected(is_write_protected) {
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

void BeebThread::SetDriveWriteProtectedMessage::ThreadHandle(CompletionFun *completion_fun,
                                                             ThreadState *ts) const {
    (void)completion_fun;

    ASSERT(m_drive >= 0 && m_drive < NUM_DRIVES);

    ts->beeb->SetDriveWriteProtected(m_drive, m_is_write_protected);
    ts->beeb_thread->m_is_drive_write_protected[m_drive].store(m_is_write_protected,
                                                               std::memory_order_release);
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

BeebThread::BeebStateMessage::BeebStateMessage(std::shared_ptr<const BeebState> state,
                                               bool user_initiated)
    : m_state(std::move(state))
    , m_user_initiated(user_initiated) {
}

const std::shared_ptr<const BeebState> &BeebThread::BeebStateMessage::GetBeebState() const {
    return m_state;
}

void BeebThread::BeebStateMessage::ThreadHandle(CompletionFun *completion_fun,
                                                ThreadState *ts) const {
    (void)completion_fun, (void)ts;
    //beeb_thread->ThreadReplaceBeeb(ts,this->GetBeebState()->CloneBBCMicro(),0);
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

BeebThread::LoadStateMessage::LoadStateMessage(std::shared_ptr<const BeebState> state,
                                               bool verbose)
    : BeebStateMessage(std::move(state), true)
    , m_verbose(verbose) {
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

bool BeebThread::LoadStateMessage::ThreadPrepare(std::shared_ptr<Message> *ptr,
                                                 CompletionFun *completion_fun,
                                                 ThreadState *ts) {
    if (!PrepareUnlessReplayingOrHalted(ptr, completion_fun, ts)) {
        if (m_verbose) {
            ts->msgs.e.f("Can't load a saved state while replaying or halted.\n");
        }

        return false;
    }

    if (ts->timeline_mode == BeebThreadTimelineMode_Record) {
        return false;
    }

    ts->beeb_thread->ThreadReplaceBeebFromState(ts,
                                                this->GetBeebState(),
                                                BeebThreadReplaceFlag_ResetKeyState);

    return true;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

BeebThread::LoadTimelineStateMessage::LoadTimelineStateMessage(std::shared_ptr<const BeebState> state,
                                                               bool verbose)
    : BeebStateMessage(std::move(state), true)
    , m_verbose(verbose) {
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

bool BeebThread::LoadTimelineStateMessage::ThreadPrepare(std::shared_ptr<Message> *ptr,
                                                         CompletionFun *completion_fun,
                                                         ThreadState *ts) {
    if (!PrepareUnlessReplayingOrHalted(ptr, completion_fun, ts)) {
        if (m_verbose) {
            ts->msgs.e.f("Can't load a saved state while replaying or halted.\n");
        }

        return false;
    }

    if (ts->timeline_mode == BeebThreadTimelineMode_Record) {
        ts->beeb_thread->ThreadTruncateTimeline(ts, this->GetBeebState());
    }

    ts->beeb_thread->ThreadReplaceBeebFromState(ts,
                                                this->GetBeebState(),
                                                BeebThreadReplaceFlag_ResetKeyState);

    ptr->reset();
    return true;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

BeebThread::DeleteTimelineStateMessage::DeleteTimelineStateMessage(std::shared_ptr<const BeebState> state)
    : BeebStateMessage(std::move(state), true) {
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

bool BeebThread::DeleteTimelineStateMessage::ThreadPrepare(std::shared_ptr<Message> *ptr,
                                                           CompletionFun *completion_fun,
                                                           ThreadState *ts) {
    if (!PrepareUnlessReplaying(ptr, completion_fun, ts)) {
        return false;
    }

    ts->beeb_thread->ThreadDeleteTimelineState(ts, this->GetBeebState());
    ptr->reset();
    return true;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

BeebThread::SaveStateMessage::SaveStateMessage(bool verbose)
    : m_verbose(verbose) {
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

bool BeebThread::SaveStateMessage::ThreadPrepare(std::shared_ptr<Message> *ptr,
                                                 CompletionFun *completion_fun,
                                                 ThreadState *ts) {
    uint32_t impediments = ts->beeb->GetCloneImpediments();
    if (impediments != 0) {
        ts->msgs.e.f("Can't save state, due to: %s\n", GetCloneImpedimentsDescription(impediments).c_str());
        return false;
    }

    if (!PrepareUnlessReplayingOrHalted(ptr, completion_fun, ts)) {
        return false;
    }

    auto &&state = std::make_shared<BeebState>(*ts->beeb->GetCloneableUniqueState());
    state->name = GetTimeString(GetUTCTimeNow());

    if (m_verbose) {
        std::string time_str = GetCycleCountString(state->cycle_count);
        ts->msgs.i.f("Saved state: %s\n", time_str.c_str());
    }

    BeebWindows::AddSavedState(state);

    *ptr = std::make_shared<BeebStateMessage>(std::move(state), true);

    return true;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

BeebThread::StartReplayMessage::StartReplayMessage(std::shared_ptr<const BeebState> start_state)
    : m_start_state(std::move(start_state)) {
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

bool BeebThread::StartReplayMessage::ThreadPrepare(std::shared_ptr<Message> *ptr,
                                                   CompletionFun *completion_fun,
                                                   ThreadState *ts) {
    (void)ptr, (void)completion_fun;

    if (ts->timeline_mode == BeebThreadTimelineMode_Record) {
        // Not valid in record mode.
        return false;
    }

    size_t index;
    if (!ts->beeb_thread->ThreadFindTimelineEventListIndexByBeebState(ts,
                                                                      &index,
                                                                      m_start_state)) {
        return false;
    }

    if (ts->timeline_mode == BeebThreadTimelineMode_None) {
        if (ts->beeb) {
            ts->timeline_replay_old_state = std::make_shared<BeebState>(*ts->beeb->GetCloneableUniqueState());
        }
    }

    ts->timeline_mode = BeebThreadTimelineMode_Replay;
    ts->timeline_replay_list_index = index;
    ts->timeline_replay_list_event_index = ~(size_t)0;
    ts->beeb_thread->ThreadNextReplayEvent(ts);
    ts->timeline_replay_time_cycle_count = m_start_state->cycle_count;

    LOGF(REPLAY, "replay initiated: list index=%zu, list event index=%zu, replay cycles=%" PRIu64 "\n",
         ts->timeline_replay_list_index,
         ts->timeline_replay_list_event_index,
         ts->timeline_replay_time_cycle_count.n);

    ts->beeb_thread->ThreadReplaceBeebFromState(ts, m_start_state, 0);

    ts->beeb_thread->ThreadCheckTimeline(ts);

    return true;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

bool BeebThread::StopReplayMessage::ThreadPrepare(std::shared_ptr<Message> *ptr,
                                                  CompletionFun *completion_fun,
                                                  ThreadState *ts) {
    (void)ptr, (void)completion_fun;

    if (ts->timeline_mode != BeebThreadTimelineMode_Replay) {
        return false;
    }

    ts->beeb_thread->ThreadStopReplay(ts);

    return true;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

bool BeebThread::StartRecordingMessage::ThreadPrepare(std::shared_ptr<Message> *ptr,
                                                      CompletionFun *completion_fun,
                                                      ThreadState *ts) {
    if (!PrepareUnlessReplaying(ptr, completion_fun, ts)) {
        return false;
    }

    if (ts->timeline_mode != BeebThreadTimelineMode_None) {
        return false;
    }

    uint32_t impediments = ts->beeb->GetCloneImpediments();
    if (impediments != 0) {
        ts->msgs.e.f("Can't record, due to: %s\n", GetCloneImpedimentsDescription(impediments).c_str());
        return false;
    }

    ts->beeb_thread->ThreadClearRecording(ts);

    ts->timeline_mode = BeebThreadTimelineMode_Record;

    bool good_save_state = ts->beeb_thread->ThreadRecordSaveState(ts, true);
    (void)good_save_state;
    ASSERT(good_save_state);

    ptr->reset();
    return true;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

bool BeebThread::StopRecordingMessage::ThreadPrepare(std::shared_ptr<Message> *ptr,
                                                     CompletionFun *completion_fun,
                                                     ThreadState *ts) {
    (void)completion_fun;

    ts->beeb_thread->ThreadStopRecording(ts);

    ptr->reset();
    return true;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

bool BeebThread::ClearRecordingMessage::ThreadPrepare(std::shared_ptr<Message> *ptr,
                                                      CompletionFun *completion_fun,
                                                      ThreadState *ts) {
    (void)completion_fun;

    ts->beeb_thread->ThreadClearRecording(ts);

    ptr->reset();
    return true;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

#if BBCMICRO_TRACE
BeebThread::StartTraceMessage::StartTraceMessage(const TraceConditions &conditions,
                                                 size_t max_num_bytes)
    : m_conditions(conditions)
    , m_max_num_bytes(max_num_bytes) {
}
#endif

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

#if BBCMICRO_TRACE
bool BeebThread::StartTraceMessage::ThreadPrepare(std::shared_ptr<Message> *ptr,
                                                  CompletionFun *completion_fun,
                                                  ThreadState *ts) {
    ts->trace_conditions = m_conditions;
    ts->trace_max_num_bytes = m_max_num_bytes;

    ts->beeb_thread->ThreadStartTrace(ts);

    CallCompletionFunSuccess(completion_fun);

    ptr->reset();
    return true;
}
#endif

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

#if BBCMICRO_TRACE
bool BeebThread::StopTraceMessage::ThreadPrepare(std::shared_ptr<Message> *ptr,
                                                 CompletionFun *completion_fun,
                                                 ThreadState *ts) {
    ts->beeb_thread->ThreadStopTrace(ts);

    CallCompletionFunSuccess(completion_fun);

    ptr->reset();
    return true;
}
#endif

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

#if BBCMICRO_TRACE
bool BeebThread::CancelTraceMessage::ThreadPrepare(std::shared_ptr<Message> *ptr,
                                                   CompletionFun *completion_fun,
                                                   ThreadState *ts) {
    ts->beeb_thread->ThreadCancelTrace(ts);

    CallCompletionFunSuccess(completion_fun);

    ptr->reset();
    return true;
}
#endif

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

BeebThread::CloneWindowMessage::CloneWindowMessage(BeebWindowInitArguments init_arguments)
    : m_init_arguments(std::move(init_arguments)) {
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

bool BeebThread::CloneWindowMessage::ThreadPrepare(std::shared_ptr<Message> *ptr,
                                                   CompletionFun *completion_fun,
                                                   ThreadState *ts) {
    (void)completion_fun;

    BeebWindowInitArguments init_arguments = m_init_arguments;

    //init_arguments.initially_paused=false;
    init_arguments.initial_state = ts->beeb_thread->ThreadSaveState(ts);
    init_arguments.default_config = ts->current_config;

    PushNewWindowMessage(init_arguments);

    ptr->reset();
    return true;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

BeebThread::StartPasteMessage::StartPasteMessage(std::vector<uint8_t> text,
                                                 uint32_t flags,
                                                 double osword_0_timeout_seconds)
    : m_text(std::move(text))
    , m_flags(flags)
    , m_osword_0_timeout_seconds(osword_0_timeout_seconds) {
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

bool BeebThread::StartPasteMessage::ThreadPrepare(std::shared_ptr<Message> *ptr,
                                                  CompletionFun *completion_fun,
                                                  ThreadState *ts) {
    // In principle, it ought to be OK to initaite a paste when halted,
    // but it's probably not very useful.
    if (!PrepareUnlessReplayingOrHalted(ptr, completion_fun, ts)) {
        return false;
    }

    ThreadCallSharedCompletionFunFailure(ts, std::move(ts->paste_completion_fun), BeebThreadCompletionFunResult_Discarded, "paste was stopped by a new paste starting");

    return true;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

void BeebThread::StartPasteMessage::ThreadHandle(CompletionFun *completion_fun,
                                                 ThreadState *ts) const {
    ASSERT(!ts->paste_completion_fun);

    ts->paste_flags = m_flags;
    if (!!*completion_fun) {
        // either way, the completion call will have to wait.
        ts->paste_completion_fun = std::make_shared<CompletionFun>(std::move(*completion_fun));
        *completion_fun = nullptr;
    }

    if (m_flags & BeebThreadPasteFlag_WaitForOSWORD0) {
        if (!!ts->paste_completion_fun) {
            std::shared_ptr<CompletionFun> paste_completion_fun = std::move(ts->paste_completion_fun);

            // It's safe to capture ts, as this is ts->completion_fun. It won't get called once ts is destroyed.
            ts->paste_completion_fun = std::make_shared<CompletionFun>([ts,
                                                                        osword_0_timeout_seconds = m_osword_0_timeout_seconds,
                                                                        paste_completion_fun](BeebThreadCompletionFunResult result, const char *failure_text) mutable -> void {
                if (result == BeebThreadCompletionFunResult_Success) {
                    // TODO: feels most useful to skip OSWORD 0s during *EXEC. But maybe it's arguable.
                    ts->beeb_thread->ThreadAddOSWORD0Callback(ts, std::make_shared<CallSharedCompletionFunOSWORD0Callback>(paste_completion_fun, false));

                    if (osword_0_timeout_seconds > 0.) {
                        ts->beeb_thread->ThreadAddCompletionTimeout(ts, paste_completion_fun, osword_0_timeout_seconds);
                    }
                } else {
                    ThreadCallSharedCompletionFunFailure(ts, std::move(paste_completion_fun), result, failure_text);
                }
            });
        }
    }

    ts->beeb_thread->ThreadStartPaste(ts, m_text);
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

bool BeebThread::StopPasteMessage::ThreadPrepare(std::shared_ptr<Message> *ptr,
                                                 CompletionFun *completion_fun,
                                                 ThreadState *ts) {
    // TODO: would be useful to be able to stop a paste when halted, surely?
    return PrepareUnlessReplayingOrHalted(ptr, completion_fun, ts);
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

void BeebThread::StopPasteMessage::ThreadHandle(CompletionFun *completion_fun,
                                                ThreadState *ts) const {
    (void)completion_fun;

    ts->beeb->StopPaste();
    ts->beeb_thread->m_is_pasting.store(false, std::memory_order_release);
    ThreadCallSharedCompletionFunFailure(ts, std::move(ts->paste_completion_fun), BeebThreadCompletionFunResult_Cancelled, "paste was stopped explicitly");
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

#if BBCMICRO_DEBUGGER
BeebThread::DebugSetByteMessage::DebugSetByteMessage(uint16_t addr,
                                                     uint32_t dso,
                                                     bool mos,
                                                     uint8_t value)
    : m_addr(addr)
    , m_dso(dso)
    , m_mos(mos)
    , m_value(value) {
}
#endif

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

#if BBCMICRO_DEBUGGER
bool BeebThread::DebugSetByteMessage::ThreadPrepare(std::shared_ptr<Message> *ptr,
                                                    CompletionFun *completion_fun,
                                                    ThreadState *ts) {
    return PrepareUnlessReplaying(ptr, completion_fun, ts);
}
#endif

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

#if BBCMICRO_DEBUGGER
void BeebThread::DebugSetByteMessage::ThreadHandle(CompletionFun *completion_fun,
                                                   ThreadState *ts) const {
    (void)completion_fun;

    M6502Word addr = {m_addr};

    ts->beeb->DebugSetBytes(addr, m_dso, m_mos, &m_value, 1);
}
#endif

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

#if BBCMICRO_DEBUGGER
BeebThread::DebugSetBytesMessage::DebugSetBytesMessage(uint16_t addr,
                                                       uint32_t dso,
                                                       bool mos,
                                                       std::vector<uint8_t> values)
    : m_addr(addr)
    , m_dso(dso)
    , m_mos(mos)
    , m_values(std::move(values)) {
}
#endif

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

#if BBCMICRO_DEBUGGER
bool BeebThread::DebugSetBytesMessage::ThreadPrepare(std::shared_ptr<Message> *ptr,
                                                     CompletionFun *completion_fun,
                                                     ThreadState *ts) {
    return PrepareUnlessReplaying(ptr, completion_fun, ts);
}
#endif

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

#if BBCMICRO_DEBUGGER
void BeebThread::DebugSetBytesMessage::ThreadHandle(CompletionFun *completion_fun,
                                                    ThreadState *ts) const {
    (void)completion_fun;

    ts->beeb->DebugSetBytes({m_addr}, m_dso, m_mos, m_values.data(), m_values.size());
}
#endif

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

#if BBCMICRO_DEBUGGER
BeebThread::DebugSetExtByteMessage::DebugSetExtByteMessage(uint32_t addr_, uint8_t value_)
    : m_addr(addr_)
    , m_value(value_) {
}
#endif

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

#if BBCMICRO_DEBUGGER
bool BeebThread::DebugSetExtByteMessage::ThreadPrepare(std::shared_ptr<Message> *ptr,
                                                       CompletionFun *completion_fun,
                                                       ThreadState *ts) {
    return PrepareUnlessReplaying(ptr, completion_fun, ts);
}
#endif

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

#if BBCMICRO_DEBUGGER
void BeebThread::DebugSetExtByteMessage::ThreadHandle(CompletionFun *completion_fun,
                                                      ThreadState *ts) const {
    (void)completion_fun;

    ts->beeb->SetExtMemory(m_addr, m_value);
}
#endif

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

#if BBCMICRO_DEBUGGER
BeebThread::DebugModifyAddressDebugFlags::DebugModifyAddressDebugFlags(M6502Word addr, uint32_t dso, uint8_t clear_flags, uint8_t set_flags)
    : m_addr(addr)
    , m_dso(dso)
    , m_clear_flags(clear_flags)
    , m_set_flags(set_flags) {
}
#endif

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

#if BBCMICRO_DEBUGGER
bool BeebThread::DebugModifyAddressDebugFlags::ThreadPrepare(std::shared_ptr<Message> *ptr,
                                                             CompletionFun *completion_fun,
                                                             ThreadState *ts) {
    (void)completion_fun;

    ts->beeb->DebugModifyAddressDebugFlags(m_addr, m_dso, m_clear_flags, m_set_flags);

    ptr->reset();
    return true;
}
#endif

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

#if BBCMICRO_DEBUGGER
BeebThread::DebugSetAddressDebugFlags::DebugSetAddressDebugFlags(M6502Word addr, uint32_t dso, uint8_t flags)
    : DebugModifyAddressDebugFlags(addr, dso, ~flags, flags) {
}
#endif

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

#if BBCMICRO_DEBUGGER
BeebThread::DebugModifyByteDebugFlags::DebugModifyByteDebugFlags(BigPageIndex big_page_index, uint16_t offset, uint8_t clear_flags, uint8_t set_flags)
    : m_big_page_index(big_page_index)
    , m_offset(offset)
    , m_clear_flags(clear_flags)
    , m_set_flags(set_flags) {
    ASSERT(m_big_page_index.i < NUM_BIG_PAGES);
    ASSERT(offset < BIG_PAGE_SIZE_BYTES);
}
#endif

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

#if BBCMICRO_DEBUGGER
bool BeebThread::DebugModifyByteDebugFlags::ThreadPrepare(std::shared_ptr<Message> *ptr,
                                                          CompletionFun *completion_fun,
                                                          ThreadState *ts) {
    (void)completion_fun;

    ts->beeb->DebugModifyReadByteDebugFlags(m_big_page_index, m_offset, m_clear_flags, m_set_flags);

    ptr->reset();
    return true;
}
#endif

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

#if BBCMICRO_DEBUGGER
BeebThread::DebugSetByteDebugFlags::DebugSetByteDebugFlags(BigPageIndex big_page_index, uint16_t offset, uint8_t flags)
    : DebugModifyByteDebugFlags(big_page_index, offset, ~flags, flags) {
}
#endif

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

#if BBCMICRO_DEBUGGER
bool BeebThread::DebugClearBreakpoints::ThreadPrepare(std::shared_ptr<Message> *ptr,
                                                      CompletionFun *completion_fun,
                                                      ThreadState *ts) {
    (void)completion_fun;

    ts->beeb->DebugResetAllAddressAndByteDebugFlags();

    ptr->reset();

    return true;
}
#endif

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

BeebThread::CreateTimelineVideoMessage::CreateTimelineVideoMessage(std::shared_ptr<const BeebState> state,
                                                                   std::unique_ptr<VideoWriter> video_writer)
    : m_state(std::move(state))
    , m_video_writer(std::move(video_writer)) {
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

bool BeebThread::CreateTimelineVideoMessage::ThreadPrepare(std::shared_ptr<Message> *ptr,
                                                           CompletionFun *completion_fun,
                                                           ThreadState *ts) {
    (void)completion_fun;

    size_t index;
    if (!ts->beeb_thread->ThreadFindTimelineEventListIndexByBeebState(ts, &index, m_state)) {
        return false;
    }

    TimelineEventList video_event_list;
    video_event_list.state_event = ts->timeline_event_lists[index].state_event;
    for (size_t i = index; i < ts->timeline_event_lists.size(); ++i) {
        const TimelineEventList *list = &ts->timeline_event_lists[i];
        video_event_list.events.insert(video_event_list.events.end(),
                                       list->events.begin(),
                                       list->events.end());
    }

    video_event_list.events.push_back(ts->timeline_end_event);

    auto job = std::make_shared<WriteVideoJob>(std::move(video_event_list),
                                               std::move(m_video_writer));
    BeebWindows::AddJob(job);

    ptr->reset();
    return true;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

BeebThread::CallbackMessage::CallbackMessage(std::function<void(BBCMicro *)> prepare_callback)
    : m_prepare_callback(std::move(prepare_callback)) {
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

BeebThread::CallbackMessage::CallbackMessage(std::function<void(BBCMicro *)> prepare_callback, std::function<void(BBCMicro *)> replay_callback)
    : m_prepare_callback(prepare_callback)
    , m_replay_callback(replay_callback) {
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

bool BeebThread::CallbackMessage::ThreadPrepare(std::shared_ptr<Message> *ptr,
                                                CompletionFun *completion_fun,
                                                ThreadState *ts) {
    (void)completion_fun;

    if (m_prepare_callback) {
        m_prepare_callback(ts->beeb);
    }

    if (!m_replay_callback) {
        ptr->reset();
    }

    return true;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

void BeebThread::CallbackMessage::ThreadHandle(CompletionFun *completion_fun,
                                               ThreadState *ts) const {
    (void)completion_fun;

    ASSERT(m_replay_callback);

    m_replay_callback(ts->beeb);
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

BeebThread::TimingMessage::TimingMessage(uint64_t max_sound_units)
    : m_max_sound_units(max_sound_units) {
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

bool BeebThread::TimingMessage::ThreadPrepare(std::shared_ptr<Message> *ptr,
                                              CompletionFun *completion_fun,
                                              ThreadState *ts) {
    (void)completion_fun;

    // Quantize stop point to prevous 2 MHz cycle count, so that any error means
    // the CPU runs ahead of the stop point. The message handling counts system
    // cycles, and the emulation loop counts video cycles, and they aren't the
    // same. Don't let the CPU stop behind the stop point when unnecessary,
    // because the message handling interprets that as the emulation missing its
    // speed target, and the loop turns into CPU-pinning polling.
    //
    // (This isn't quite the wrong fix, but, really, the emulation loop should
    // just run the correct number of system cycles...)
    ts->next_stop_cycles.n = (m_max_sound_units << LSHIFT_SOUND_CLOCK_TO_CYCLE_COUNT) - ((1 << LSHIFT_2MHZ_TO_CYCLE_COUNT) - 1);

    // The new next stop can be sooner than the old next stop when the speed
    // limit is being reduced.

    //printf("%s: was %" PRIu64 ", now %" PRIu64 " (%" PRId64 ")\n",__func__,old,ts->next_stop_2MHz_cycles,ts->next_stop_2MHz_cycles-old);

#if LOGGING
    beeb_thread->m_audio_thread_data->num_executed_cycles.store(*ts->num_executed_2MHz_cycles,
                                                                std::memory_order_release);
#endif

    ptr->reset();
    return true;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

BeebThread::BeebLinkResponseMessage::BeebLinkResponseMessage(std::vector<uint8_t> data)
    : m_data(std::move(data)) {
}

bool BeebThread::BeebLinkResponseMessage::ThreadPrepare(std::shared_ptr<Message> *ptr,
                                                        CompletionFun *completion_fun,
                                                        ThreadState *ts) {
    (void)completion_fun;

    if (ts->timeline_mode != BeebThreadTimelineMode_None) {
        return false;
    }

    ts->beeb->SendBeebLinkResponse(std::move(m_data));

    ptr->reset();
    return true;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

BeebThread::SetPrinterEnabledMessage::SetPrinterEnabledMessage(bool enabled)
    : m_enabled(enabled) {
}

void BeebThread::SetPrinterEnabledMessage::ThreadHandle(CompletionFun *completion_fun,
                                                        ThreadState *ts) const {
    (void)completion_fun;

    ts->beeb->SetPrinterEnabled(m_enabled);
    ts->beeb_thread->m_is_printer_enabled.store(m_enabled, std::memory_order_release);
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

BeebThread::ResetPrinterBufferMessage::ResetPrinterBufferMessage() {
}

bool BeebThread::ResetPrinterBufferMessage::ThreadPrepare(std::shared_ptr<Message> *ptr,
                                                          CompletionFun *completion_fun,
                                                          ThreadState *ts) {
    (void)completion_fun, (void)ts;

    ts->beeb_thread->m_printer_buffer.Clear();
    ptr->reset();
    return true;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

BeebThread::MouseMotionMessage::MouseMotionMessage(int dx, int dy)
    : m_dx(dx)
    , m_dy(dy) {
}

void BeebThread::MouseMotionMessage::ThreadHandle(CompletionFun *completion_fun,
                                                  ThreadState *ts) const {
    (void)completion_fun;

    ts->beeb->AddMouseMotion(m_dx, m_dy);
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

BeebThread::MouseButtonsMessage::MouseButtonsMessage(uint8_t mask, uint8_t value)
    : m_mask(mask)
    , m_value(value) {
}

void BeebThread::MouseButtonsMessage::ThreadHandle(CompletionFun *completion_fun,
                                                   ThreadState *ts) const {
    (void)completion_fun;

    ts->beeb->SetMouseButtons(m_mask, m_value);
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

bool BeebThread::MainThreadIsReadyMessage::ThreadPrepare(std::shared_ptr<Message> *ptr,
                                                         CompletionFun *completion_fun,
                                                         ThreadState *ts) {
    (void)completion_fun;

    ts->is_main_thread_ready = true;

    ptr->reset();

    return true;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

BeebThread::AddOSWORD0CallbackMessage::AddOSWORD0CallbackMessage(std::shared_ptr<OSWORD0Callback> callback)
    : m_callback(std::move(callback)) {
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

bool BeebThread::AddOSWORD0CallbackMessage::ThreadPrepare(std::shared_ptr<Message> *ptr,
                                                          CompletionFun *completion_fun,
                                                          ThreadState *ts) {
    (void)completion_fun;

    ThreadAddOSWORD0Callback(ts, m_callback);

    ptr->reset();

    return true;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

BeebThread::RemoveOSWORD0CallbackMessage::RemoveOSWORD0CallbackMessage(std::shared_ptr<OSWORD0Callback> callback)
    : m_callback(std::move(callback)) {
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

bool BeebThread::RemoveOSWORD0CallbackMessage::ThreadPrepare(std::shared_ptr<Message> *ptr,
                                                             CompletionFun *completion_fun,
                                                             ThreadState *ts) {
    (void)completion_fun;

    ThreadRemoveOSWORD0Callback(ts, m_callback);

    ptr->reset();

    return true;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

BeebThread::AddOSWRCHCallbackMessage::AddOSWRCHCallbackMessage(std::shared_ptr<OSWRCHCallback> callback)
    : m_callback(std::move(callback)) {
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

bool BeebThread::AddOSWRCHCallbackMessage::ThreadPrepare(std::shared_ptr<Message> *ptr,
                                                         CompletionFun *completion_fun,
                                                         ThreadState *ts) {
    (void)completion_fun;

    ThreadAddOSWRCHCallback(ts, m_callback);

    ptr->reset();

    return true;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

BeebThread::RemoveOSWRCHCallbackMessage::RemoveOSWRCHCallbackMessage(std::shared_ptr<OSWRCHCallback> callback)
    : m_callback(std::move(callback)) {
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

bool BeebThread::RemoveOSWRCHCallbackMessage::ThreadPrepare(std::shared_ptr<Message> *ptr,
                                                            CompletionFun *completion_fun,
                                                            ThreadState *ts) {
    (void)completion_fun;

    ThreadRemoveOSWRCHCallback(ts, m_callback, true);

    ptr->reset();

    return true;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

BeebThread::AddBRKCallbackMessage::AddBRKCallbackMessage(std::shared_ptr<BRKCallback> callback)
    : m_callback(std::move(callback)) {
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

bool BeebThread::AddBRKCallbackMessage::ThreadPrepare(std::shared_ptr<Message> *ptr,
                                                      CompletionFun *completion_fun,
                                                      ThreadState *ts) {
    (void)completion_fun;

    ThreadAddBRKCallback(ts, m_callback);

    ptr->reset();

    return true;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

BeebThread::RemoveBRKCallbackMessage::RemoveBRKCallbackMessage(std::shared_ptr<BRKCallback> callback)
    : m_callback(std::move(callback)) {
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

bool BeebThread::RemoveBRKCallbackMessage::ThreadPrepare(std::shared_ptr<Message> *ptr,
                                                         CompletionFun *completion_fun,
                                                         ThreadState *ts) {
    (void)completion_fun;

    ThreadRemoveBRKCallback(ts, m_callback);

    ptr->reset();

    return true;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

BeebThread::SetMouseMessage::SetMouseMessage(bool mouse)
    : m_mouse(mouse) {
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

void BeebThread::SetMouseMessage::ThreadHandle(CompletionFun *completion_fun,
                                               ThreadState *ts) const {
    (void)completion_fun; //already handled.

    ts->beeb->SetMouse(m_mouse);
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

bool BeebThread::KeyStates::GetState(BeebKey key) const {
    ASSERT(key >= 0 && (int)key < 128);

    uint8_t index = key >> 6 & 1;
    uint64_t mask = 1ull << (key & 63);

    uint64_t state = m_flags[index].load(std::memory_order_acquire) & mask;
    return !!state;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

void BeebThread::KeyStates::SetState(BeebKey key, bool state) {
    ASSERT(key >= 0 && (int)key < 128);

    uint8_t index = key >> 6 & 1;
    uint64_t mask = 1ull << (key & 63);

    if (state) {
        m_flags[index].fetch_or(mask, std::memory_order_acq_rel);
    } else {
        m_flags[index].fetch_and(~mask, std::memory_order_acq_rel);
    }
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

BeebThread::BeebThread(std::shared_ptr<MessageList> message_list,
                       std::shared_ptr<MetricSet> metric_set,
                       uint32_t sound_device_id,
                       int sound_freq,
                       size_t sound_buffer_size_samples,
                       BeebLoadedConfig default_loaded_config,
                       std::vector<TimelineEventList> initial_timeline_event_lists,
                       bool is_main_thread_ready)
    : m_uid(g_next_uid++)
    , m_is_main_thread_ready(is_main_thread_ready)
    , m_default_loaded_config(std::move(default_loaded_config))
    , m_initial_timeline_event_lists(std::move(initial_timeline_event_lists))
    , m_video_output(NUM_VIDEO_UNITS)
    , m_sound_output(NUM_AUDIO_UNITS)
    , m_message_list(std::move(message_list))
    , m_metric_set(std::move(metric_set)) {
    m_sound_device_id = sound_device_id;

    ASSERT(sound_freq >= 0);
    m_audio_thread_data = new AudioThreadData((uint64_t)sound_freq, (uint64_t)sound_buffer_size_samples, 100);

    this->SetBBCVolume(MAX_DB, false);
    this->SetDiscVolume(MAX_DB, false);

    MUTEX_SET_NAME(m_mutex, "BeebThread");
    MUTEX_SET_NAME(m_timeline_state_mutex, "BeebThread timeline_state");
    MUTEX_SET_NAME(m_last_trace_mutex, "BeebThread last_trace");
#if BBCMICRO_DEBUGGER
    MUTEX_SET_NAME(m_beeb_state_mutex, "BeebThread beeb_state");
#endif
    m_mq.SetName("BeebThread MQ");

    m_mq_polls_counter = MetricSet::CreateCounter(m_metric_set, "MQ polls");
    m_mq_waits_counter = MetricSet::CreateCounter(m_metric_set, "MQ waits");
    m_message_latency_timer_def = MetricSet::CreateTimerDef(m_metric_set, "MQ msg latency");
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

BeebThread::~BeebThread() {
    this->Stop();

    delete m_audio_thread_data;
    m_audio_thread_data = nullptr;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

bool BeebThread::Start() {
    try {
        m_thread = std::thread(std::bind(&BeebThread::ThreadMain, this));

        // Don't exit until the thread state is set up.
        //
        // I had a one-off crash due to the UI trying to do a LockBeeb
        // before ThreadMain had got as far as setting up
        // m_thread_state. ThreadMain could indeed take any amount of
        // time to get to that point, and the mutex isn't locked for
        // the whole period, so there's a potential race condition
        // here.
        //
        // (The spin loop is OK, under the circumstances, but should
        // replace this with some kind of unique_lock hand-off.)
        for (;;) {
            {
                LockGuard<Mutex> lock(m_mutex);

                if (m_thread_state) {
                    break;
                }
            }

            SleepMS(1);
        }
    } catch (const std::system_error &) {
        return false;
    }

    return true;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

void BeebThread::Stop() {
    if (m_thread.joinable()) {
        this->Send(std::make_shared<StopMessage>());
        m_thread.join();
    }
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

bool BeebThread::IsStarted() const {
    return m_thread.joinable();
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

CycleCount BeebThread::GetEmulatedCycles() const {
    return m_num_cycles.load(std::memory_order_acquire);
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

OutputDataBuffer<VideoDataUnit> *BeebThread::GetVideoOutput() {
    return &m_video_output;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

void BeebThread::Send(std::shared_ptr<Message> message) {
    m_mq.ProducerPush(SentMessage{std::move(message)});
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

void BeebThread::Send(std::shared_ptr<Message> message,
                      Message::CompletionFun completion_fun) {
    m_mq.ProducerPush(SentMessage{std::move(message), std::move(completion_fun)});
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

void BeebThread::SendTimingMessage(uint64_t max_sound_units) {
    m_mq.ProducerPushIndexed(0, SentMessage{std::make_shared<TimingMessage>(max_sound_units)});
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

bool BeebThread::AreNonTimingMessagesPending() const {
    bool pending;
    m_mq.ProducerGetQueueState(&pending, nullptr);
    return pending;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

bool BeebThread::IsPasting() const {
    return m_is_pasting.load(std::memory_order_acquire);
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

//bool BeebThread::IsCopying() const {
//    return m_is_copying.load(std::memory_order_acquire);
//}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

#if BBCMICRO_TRACE
const volatile TraceStats *BeebThread::GetTraceStats() const {
    if (m_is_tracing.load(std::memory_order_acquire)) {
        return &m_trace_stats;
    } else {
        return nullptr;
    }
}
#endif

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

bool BeebThread::IsSpeedLimited() const {
    return m_is_speed_limited.load(std::memory_order_acquire);
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

float BeebThread::GetSpeedScale() const {
    return m_speed_scale.load(std::memory_order_acquire);
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

//bool BeebThread::IsPaused() const {
//    LockGuard<Mutex> lock(m_mutex);
//
//    return m_paused;
//}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

std::shared_ptr<const UEFReader> BeebThread::GetTape() const {
    LockGuard<Mutex> lock(m_mutex);

    return m_tape;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

std::shared_ptr<const DiscImage> BeebThread::GetDiscImage(UniqueLock<Mutex> *lock, int drive) const {
    ASSERT(drive >= 0 && drive < NUM_DRIVES);

    *lock = UniqueLock<Mutex>(m_mutex);

    return m_disc_images[drive];
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

uint32_t BeebThread::GetLEDs() {
    uint32_t leds = m_leds.exchange(0, std::memory_order_acq_rel);
    if (leds & LEDS_UPDATED) {
        m_last_leds = leds & ~LEDS_UPDATED;
    }
    return m_last_leds;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

bool BeebThread::GetKeyState(BeebKey beeb_key) const {
    ASSERT(beeb_key >= 0);
    return m_effective_key_states.GetState(beeb_key);
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

std::vector<uint8_t> BeebThread::GetNVRAM() const {
    LockGuard<Mutex> lock(m_mutex);

    std::vector<uint8_t> nvram = m_thread_state->beeb->GetNVRAM();
    return nvram;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

std::shared_ptr<const BBCMicroType> BeebThread::GetBBCMicroType() const {
    LockGuard<Mutex> lock(m_mutex);

    return m_bbc_micro_type;
}

BBCMicroTypeID BeebThread::GetBBCMicroTypeID() const {
    return m_beeb_type_id.load(std::memory_order_acquire);
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

uint32_t BeebThread::GetBBCMicroCloneImpediments() const {
    return m_clone_impediments.load(std::memory_order_acquire);
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

void BeebThread::ClearLastTrace() {
    this->SetLastTrace(nullptr);
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

std::shared_ptr<Trace> BeebThread::GetLastTrace() {
    LockGuard<Mutex> lock(m_last_trace_mutex);

    return m_last_trace;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

static void Filter(float value, float *fs, float alpha) {
    fs[0] = alpha * value + (1.f - alpha) * fs[0];
    for (size_t i = 1; i < LOW_PASS_FILTER_ORDER; ++i) {
        fs[i] = alpha * fs[i - 1] + (1.f - alpha) * fs[i];
    }
}

size_t BeebThread::AudioThreadFillAudioBuffer(float *samples,
                                              size_t num_samples,
                                              bool perfect) {
    AudioThreadData *const atd = m_audio_thread_data;
    uint64_t now_ticks = GetCurrentTickCount();

    ASSERT(num_samples <= atd->sound_buffer_size_samples);

    if (!atd) {
        return 0;
    }

    bool limit_speed = this->IsSpeedLimited();

#if LOGGING
    bool print = false;

    if (m_sound_device_id != 0) {
        if (GetSecondsFromTicks(now_ticks - atd->last_print_ticks) >= LOGGING_FREQUENCY_SECONDS) {
            print = true;
            atd->last_print_ticks = now_ticks;
        }
    }
#endif

#if LOGGING
    if (print) {
        LOGF(ATH, "Data available: %zu units in %zu chunks\n", atd->sound_chunks.total_num_units, atd->sound_chunks.num_chunks);
    }
#endif

    uint64_t units_needed_now = atd->remapper.GetNumUnits(num_samples);
    uint64_t units_needed_future = atd->remapper.GetNumUnits(num_samples * 5 / 2);

    const SoundDataUnit *sa = nullptr, *sb = nullptr;
    size_t num_sa, num_sb;
    if (!m_sound_output.GetConsumerBuffers(&sa, &num_sa, &sb, &num_sb)) {
        num_sa = 0;
        num_sb = 0;
    }

    uint64_t units_available = num_sa + num_sb;

    AudioCallbackRecord *record = nullptr;
    if (!atd->records.empty()) {
        ASSERT(atd->record0_index < atd->records.size());
        record = &atd->records[atd->record0_index];

        ++atd->record0_index;
        atd->record0_index %= atd->records.size();

        record->time = now_ticks;
        record->needed = units_needed_now;
        record->available = units_available;
    }

    uint64_t max_sound_units;
    if (limit_speed) {
        max_sound_units = atd->num_consumed_sound_units + units_needed_future;
    } else {
        max_sound_units = UINT64_MAX;
    }
    this->SendTimingMessage(max_sound_units);

    if (units_available == 0) {
        // Can't really do much with this...
        return 0;
    }

    Remapper *remapper, temp_remapper;
    if (limit_speed) {
        if (units_needed_now <= units_available) {
            remapper = &atd->remapper;
        } else {
            if (perfect) {
                // bail out and try again later.
                //m_sound_output.ConsumerUnlock(0);
                return 0;
            }

            goto use_units_available;
        }
    } else {
    use_units_available:;
        // Underflow, or no speed limiting... just eat it all, however
        // much there is.
        temp_remapper = Remapper(num_samples, units_available);
        remapper = &temp_remapper;
    }

    float *dest = samples;

    float sn_scale = 1 / 4.f * atd->bbc_sound_scale;
    float disc_sound_scale = 1.f * atd->disc_sound_scale;

#define MIXCH(CH) (VOLUMES_TABLE[unit->sn_output.ch[CH]])
#define MIXSN (sn_scale * (MIXCH(0) + MIXCH(1) + MIXCH(2) + MIXCH(3)))
#define MIXALL (disc_sound_scale * unit->disc_drive_sound + MIXSN)

    float *fs = atd->fs;
    size_t num_units_left = num_sa;
    const SoundDataUnit *unit = sa;
    uint64_t num_consumed_sound_units = 0;

    bool low_pass_filter = atd->low_pass_filter.load(std::memory_order_acquire);

    float dt = 1.f / SOUND_CLOCK_HZ;
    float rc = (float)(1. / (2 * M_PI * atd->low_pass_filter_cutoff_hz.load(std::memory_order_acquire)));
    float alpha = dt / (rc + dt);

    for (size_t sample_idx = 0; sample_idx < num_samples; ++sample_idx) {
        uint64_t num_units_ = remapper->Step();
        ASSERT(num_units_ <= SIZE_MAX);
        size_t num_units = (size_t)num_units_;

        // Nasty sample with no low pass filter. TODO: it's a bit wasteful to do
        // both... the code could do with a bit of restructuring to eliminate
        // the duplication.
        float sample2 = 0.f;
        float mix = 0.f;

        if (num_units > 0) {
            if (num_units <= num_units_left) {
                // consume NUM_UNITS contiguous units from part A or
                // part B
                for (size_t i = 0; i < num_units; ++i, ++unit) {
                    mix = MIXALL;
                    Filter(mix, fs, alpha);
                    sample2 += mix;
                }

                num_units_left -= num_units;
            } else {
                size_t i = 0;

                // consume NUM_UNITS_LEFT contiguous units from the
                // end of part A, then NUM_UNITS-NUM_UNITS_LEFT
                // contiguous units from the start of part B.

                while (i < num_units_left) {
                    mix = MIXALL;
                    Filter(mix, fs, alpha);
                    sample2 += mix;

                    ++i;
                    ++unit;
                }

                ASSERT(unit == sa + num_sa);

                ASSERT(num_sb >= num_units - num_units_left);
                num_units_left = num_sb - (num_units - num_units_left);
                unit = sb;

                while (i < num_units) {
                    mix = MIXALL;
                    Filter(mix, fs, alpha);
                    sample2 += mix;

                    ++i;
                    ++unit;
                }
            }

            sample2 /= num_units;

            m_sound_output.Consume(num_units);
            num_consumed_sound_units += num_units;
        }

        dest[sample_idx] = low_pass_filter ? fs[LOW_PASS_FILTER_ORDER - 1] : sample2;
    }

    atd->num_consumed_sound_units += num_consumed_sound_units;
    //printf("%s: needed now=%" PRIu64 "; available=%" PRIu64 "; consumed=%" PRIu64 "; needed future=%" PRIu64 "\n",__func__,units_needed_now,units_available,num_consumed_sound_units,units_needed_future);

    return num_samples;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

void BeebThread::SetBBCVolume(float db, bool mute) {
    this->SetVolume(&m_audio_thread_data->bbc_sound_scale, db, mute);
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

void BeebThread::SetDiscVolume(float db, bool mute) {
    this->SetVolume(&m_audio_thread_data->disc_sound_scale, db, mute);
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

void BeebThread::SetPowerOnTone(bool power_on_tone) {
    m_power_on_tone = power_on_tone;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

void BeebThread::SetLowPassFilter(bool low_pass_filter) {
    m_audio_thread_data->low_pass_filter.store(low_pass_filter, std::memory_order_release);
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

void BeebThread::SetLowPassFilterCutoff(int hz) {
    if (hz >= 1) {
        m_audio_thread_data->low_pass_filter_cutoff_hz.store(hz, std::memory_order_release);
    }
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

std::vector<BeebThread::AudioCallbackRecord> BeebThread::GetAudioCallbackRecords() const {
    std::vector<AudioCallbackRecord> records;
    records.reserve(m_audio_thread_data->records.size());

    {
        AudioDeviceLock lock(m_sound_device_id);

        for (size_t i = 0; i < m_audio_thread_data->records.size(); ++i) {
            size_t index = (m_audio_thread_data->record0_index + i) % m_audio_thread_data->records.size();
            records.emplace_back(m_audio_thread_data->records[index]);
        }
    }

    return records;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

void BeebThread::GetTimelineState(BeebThreadTimelineState *timeline_state) const {
    LockGuard<Mutex> lock(m_timeline_state_mutex);

    *timeline_state = m_timeline_state;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

size_t BeebThread::GetNumTimelineBeebStateEvents() const {
    LockGuard<Mutex> lock(m_mutex);

    return m_timeline_beeb_state_events_copy.size();
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

bool BeebThread::IsDriveWriteProtected(int drive) const {
    ASSERT(drive >= 0 && drive < NUM_DRIVES);

    return m_is_drive_write_protected[drive].load(std::memory_order_acquire);
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

bool BeebThread::IsParallelPrinterEnabled() const {
    return m_is_printer_enabled.load(std::memory_order_acquire);
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

size_t BeebThread::GetPrinterDataSizeBytes() const {
    return m_printer_data_size_bytes.load(std::memory_order_acquire);
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

std::vector<uint8_t> BeebThread::GetPrinterData() const {
    return m_printer_buffer.GetData();
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

uint32_t BeebThread::GetUpdateFlags() const {
    return m_update_flags.load(std::memory_order_acquire);
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

bool BeebThread::HasMouse() const {
    return !!(this->GetUpdateFlags() & BBCMicroUpdateFlag_Mouse);
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

#if BBCMICRO_DEBUGGER
std::shared_ptr<const BBCMicro::UpdateMFnData> BeebThread::GetUpdateMFnData() const {
    return m_update_mfn_data;
}
#endif

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

bool BeebThread::GetShowCursor() const {
    return m_show_cursor.load(std::memory_order_acquire);
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

void BeebThread::SetShowCursor(bool show_cursor) {
    m_show_cursor.store(show_cursor, std::memory_order_release);
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

void BeebThread::GetConfig(std::string *config_name, BeebConfig *config, BeebConfigArguments *config_arguments) const {
    LockGuard<Mutex> lock(m_mutex);

    if (config_name) {
        *config_name = m_config.name;
    }

    if (config) {
        *config = m_config;
    }

    if (config_arguments) {
        *config_arguments = m_config_arguments;
    }
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

bool BeebThread::TakeNVRAMChanged() {
    return m_nvram_changed.exchange(false, std::memory_order_acq_rel);
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

#if BBCMICRO_DEBUGGER
void BeebThread::SetForcedCRTCCursorOverrideMode(CRTCCursorOverrideMode mode) {
    LockGuard<Mutex> lock(m_mutex);

    m_crtc_cursor_override_mode = mode;
}
#endif

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

#if BBCMICRO_DEBUGGER
BBCMicroHaltReason BeebThread::DebugGetHaltReason() const {
    return m_debug_halt_reason.load(std::memory_order_acquire);
}
#endif

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

#if BBCMICRO_DEBUGGER
void BeebThread::DebugGetState(std::shared_ptr<const BBCMicroReadOnlyState> *state_ptr,
                               std::shared_ptr<const BBCMicroDebugState> *debug_state_ptr) const {
    LockGuard<Mutex> lock(m_beeb_state_mutex);

    if (state_ptr) {
        *state_ptr = m_beeb_state;
    }

    if (debug_state_ptr) {
        *debug_state_ptr = m_beeb_debug_state;
    }
}
#endif

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

std::vector<BeebThread::TimelineBeebStateEvent>
BeebThread::GetTimelineBeebStateEvents(size_t begin_index,
                                       size_t end_index) {
    ASSERT(begin_index <= PTRDIFF_MAX);
    ASSERT(end_index <= PTRDIFF_MAX);
    ASSERT(end_index >= begin_index);

    LockGuard<Mutex> lock(m_mutex);

    begin_index = std::min(begin_index, m_timeline_beeb_state_events_copy.size());
    end_index = std::min(end_index, m_timeline_beeb_state_events_copy.size());

    std::vector<TimelineBeebStateEvent> result(m_timeline_beeb_state_events_copy.begin() + (ptrdiff_t)begin_index,
                                               m_timeline_beeb_state_events_copy.begin() + (ptrdiff_t)end_index);
    return result;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

#if BBCMICRO_TRACE
bool BeebThread::ThreadHandleTraceInstructionConditions(const BBCMicro *beeb,
                                                        const M6502 *cpu,
                                                        void *context) {
    (void)beeb;
    auto ts = (ThreadState *)context;

    switch (ts->trace_state) {
    case BeebThreadTraceState_None:
        return false;

    case BeebThreadTraceState_Waiting:
        switch (ts->trace_conditions.start) {
        default:
            // start condition not instruction-related, but leave the
            // callback in, as the stop condition presumably is...
            break;

        case BeebThreadStartTraceCondition_Instruction:
            // ugh.
            if (cpu->abus.w == ts->trace_conditions.start_address) {
                ts->beeb_thread->ThreadBeebStartTrace(ts);
            }
            break;
        }
        break;

    case BeebThreadTraceState_Tracing:
        switch (ts->trace_conditions.stop) {
        default:
            // stop condition not instruction-related, so no need for
            // the callback any more.
            return false;

        case BeebThreadStopTraceCondition_BRK:
            if (cpu->opcode == 0) {
                ts->beeb_thread->ThreadStopTrace(ts);
                return false;
            }
            break;

        case BeebThreadStopTraceCondition_OSWORD0:
            // TODO: would it make sense to replace this with OSWORD0Callback? (Possibly not...)
            if (cpu->pc.w == 0xfff2 && cpu->a == 0) {
                ts->beeb_thread->ThreadStopTrace(ts);
                return false;
            }
            break;

        case BeebThreadStopTraceCondition_NumCycles:
            if (ts->num_executed_cycles->n - ts->trace_start_cycles.n >= ts->trace_conditions.stop_num_cycles.n) {
                ts->beeb_thread->ThreadStopTrace(ts);
                return false;
            }
            break;
        }
        break;
    }

    return true;
}
#endif

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

#if BBCMICRO_TRACE
bool BeebThread::ThreadHandleTraceWriteConditions(const BBCMicro *beeb,
                                                  const M6502 *cpu,
                                                  void *context) {
    (void)beeb;
    auto ts = (BeebThread::ThreadState *)context;

    switch (ts->trace_state) {
    case BeebThreadTraceState_None:
        return false;

    case BeebThreadTraceState_Waiting:
        switch (ts->trace_conditions.start) {
        default:
            // start condition not write-related, but leave the
            // callback in, as the stop condition presumably is...
            break;

        case BeebThreadStartTraceCondition_WriteAddress:
            if (cpu->abus.w == ts->trace_conditions.start_address) {
                ts->beeb_thread->ThreadBeebStartTrace(ts);
            }
            break;
        }
        break;

    case BeebThreadTraceState_Tracing:
        switch (ts->trace_conditions.stop) {
        default:
            // stop condition not write-related, so no need for
            // the callback any more.
            return false;

        case BeebThreadStopTraceCondition_WriteAddress:
            if (cpu->abus.w == ts->trace_conditions.stop_address) {
                ts->beeb_thread->ThreadStopTrace(ts);
                return false;
            }
            break;
        }
        break;
    }

    return true;
}
#endif

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

bool BeebThread::ThreadHandleOSWORD0Callbacks(const BBCMicro *beeb, const M6502 *cpu, void *context) {
    (void)beeb;
    auto ts = (ThreadState *)context;

    if (cpu->pc.w == 0xfff2 && cpu->a == 0) {
        const uint8_t *ram = beeb->GetRAM();

        bool execing = ram[0x256] != 0;

        for (std::shared_ptr<OSWORD0Callback> &callback : ts->osword_0_callbacks) {
            if (!!callback) {
                if (!callback->ThreadOnOSWORD0(ts->beeb_thread, execing)) {
                    callback = nullptr;
                    ts->update_callbacks = true;
                }
            }
        }
    }

    return true;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

bool BeebThread::ThreadHandleOSWRCHCallbacks(const BBCMicro *beeb, const M6502 *cpu, void *context) {
    (void)beeb;
    auto ts = (ThreadState *)context;

    const uint8_t *ram = beeb->GetRAM();

    // Rather tiresomely, BASIC 2 prints stuff with JMP (WRCHV). So check against WRCHV, not just
    // 0xffee.
    if (cpu->abus.b.l == ram[0x020e] && cpu->abus.b.h == ram[0x020f]) {
        for (std::shared_ptr<OSWRCHCallback> &callback : ts->oswrch_callbacks) {
            if (!!callback) {
                if (!callback->ThreadOnOSWRCH(ts->beeb_thread, cpu->a)) {
                    callback = nullptr;
                    ts->update_callbacks = true;
                }
            }
        }
    }

    return true;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

bool BeebThread::ThreadHandleBRKCallbacks(const BBCMicro *beeb, const M6502 *cpu, void *context) {
    (void)beeb;
    auto ts = (ThreadState *)context;

    if (cpu->opcode == 0x00) {
        for (std::shared_ptr<BRKCallback> &callback : ts->brk_callbacks) {
            if (!!callback) {
                if (!callback->ThreadOnBRK(ts->beeb_thread)) {
                    callback = nullptr;
                    ts->update_callbacks = true;
                }
            }
        }
    }

    return true;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

std::shared_ptr<BeebState> BeebThread::ThreadSaveState(ThreadState *ts) {
    if (const BBCMicroUniqueState *state = ts->beeb->GetCloneableUniqueState()) {
        return std::make_shared<BeebState>(*state);
    } else {
        return nullptr;
    }
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

void BeebThread::ThreadReplaceBeebFromState(ThreadState *ts, const std::shared_ptr<const BeebState> &beeb_state, uint32_t flags) {
    this->ThreadReplaceBeeb(ts, std::make_unique<BBCMicro>(*beeb_state), flags);
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

void BeebThread::ThreadReplaceBeeb(ThreadState *ts, std::unique_ptr<BBCMicro> beeb, uint32_t flags) {
    ASSERT(!!beeb);

    // this cancels any callbacks.
    if (ts->beeb) {
        for (CompletionTimeout &timeout : ts->completion_timeouts) {
            Message::CallCompletionFunFailure(std::move(*timeout.shared_completion_fun), BeebThreadCompletionFunResult_Discarded, "Emulated system is being replaced");
        }

        ThreadCallSharedCompletionFunFailure(ts, std::move(ts->paste_completion_fun), BeebThreadCompletionFunResult_Discarded, "Emulated system is being replaced");

        for (std::shared_ptr<OSWRCHCallback> &callback : ts->oswrch_callbacks) {
            if (callback) {
                if (!callback->ThreadIsPersistent()) {
                    callback->ThreadCallbackWasRemoved(false);
                    callback.reset();
                }
            }
        }

        for (const std::shared_ptr<BRKCallback> &callback : ts->brk_callbacks) {
            if (callback) {
                callback->ThreadCallbackWasRemoved(false);
            }
        }

        ts->completion_timeouts.clear();
        ts->osword_0_callbacks.clear();
        ts->brk_callbacks.clear();

        // Belt and braces...
        ThreadUpdateCallbacks(ts);
    } else {
        ASSERT(ts->completion_timeouts.empty());
        ASSERT(ts->oswrch_callbacks.empty());
        ASSERT(ts->osword_0_callbacks.empty());
        ASSERT(ts->brk_callbacks.empty());
    }

    std::shared_ptr<DiscImage> old_disc_images[NUM_DRIVES];
#if ENABLE_TAPE
    std::shared_ptr<const UEFReader> old_tape;
#endif
    {
#if BBCMICRO_DEBUGGER
        std::shared_ptr<BBCMicroDebugState> debug_state;
#endif

        if (ts->beeb) {
#if BBCMICRO_DEBUGGER
            debug_state = ts->beeb->TakeDebugState();
#endif
            ts->beeb->SetPrinterBuffer(nullptr);

            if (flags & BeebThreadReplaceFlag_KeepCurrentDiscs) {
                for (int i = 0; i < NUM_DRIVES; ++i) {
                    old_disc_images[i] = ts->beeb->TakeDiscImage(i);
                }

#if ENABLE_TAPE
                old_tape = ts->beeb->GetTape();
#endif
            }

            delete ts->beeb;
            ts->beeb = nullptr;
        }

#if BBCMICRO_DEBUGGER
        if (!debug_state) {
            // Probably just the first time round.
            ts->log.f("Creating new BBCMicro::DebugState.\n");
            debug_state = std::make_shared<BBCMicroDebugState>();
        }
#endif

        ts->beeb = beeb.release();

#if BBCMICRO_DEBUGGER
        ts->beeb->SetDebugState(std::move(debug_state));
#endif
    }

    ts->beeb->SetPrinterBuffer(&m_printer_buffer);
    ts->beeb->SetPrinterEnabled(m_is_printer_enabled.load(std::memory_order_acquire));

    ThreadUpdateCallbacks(ts);

    ts->num_executed_cycles = ts->beeb->GetCycleCountPtr();

    {
        AudioDeviceLock lock(m_sound_device_id);

        m_audio_thread_data->num_consumed_sound_units = ts->num_executed_cycles->n >> RSHIFT_CYCLE_COUNT_TO_SOUND_CLOCK;

        const SoundDataUnit *a, *b;
        size_t na, nb;
        if (m_sound_output.GetConsumerBuffers(&a, &na, &b, &nb)) {
            m_sound_output.Consume(na + nb);
        }
    }

    //m_has_nvram.store(!ts->beeb->GetNVRAM().empty(), std::memory_order_release);
    m_bbc_micro_type = ts->beeb->GetBBCMicroType();
    m_beeb_type_id.store(ts->beeb->GetTypeID(), std::memory_order_release);

    // Apply current keypresses to the emulated BBC. Reset fake shift
    // state and boot state first so that the Shift key status is set
    // properly.
    this->ThreadSetBootState(ts, false);
    this->ThreadSetFakeMetaKeyStates(ts, BeebMetaKeyState_Any, BeebMetaKeyState_Any, BeebMetaKeyState_Any);

    if (flags & BeebThreadReplaceFlag_ResetKeyState) {
        // Set BBC state from shadow state.
        for (int i = 0; i < 128; ++i) {
            this->ThreadSetKeyState(ts, (BeebKey)i, false);
        }
    } else {
        // Set shadow state from BBC state.
        for (int i = 0; i < 128; ++i) {
            bool state = !!ts->beeb->GetKeyState((BeebKey)i);
            this->ThreadSetKeyState(ts, (BeebKey)i, state);
        }
    }

    if (flags & BeebThreadReplaceFlag_KeepCurrentDiscs) {
        for (int i = 0; i < NUM_DRIVES; ++i) {
            this->ThreadSetDiscImage(ts, i, std::move(old_disc_images[i]));
        }

#if ENABLE_TAPE
        this->ThreadSetTape(ts, old_tape);
#endif
    } else {
        for (int i = 0; i < NUM_DRIVES; ++i) {
            m_disc_images[i] = ts->beeb->GetDiscImage(i);
        }

#if ENABLE_TAPE
        m_tape = ts->beeb->GetTape();
#endif
    }

#if BBCMICRO_TRACE
    if (m_is_tracing.load(std::memory_order_acquire)) {
        if (ts->trace_conditions.start == BeebThreadStartTraceCondition_Reset && (flags & BeebThreadReplaceFlag_IsReset)) {
            // The condition is fulfilled. The trace starts immediately.
            ts->trace_conditions.start = BeebThreadStartTraceCondition_Immediate;
        }

        this->ThreadStartTrace(ts);
    }
#endif

    ts->beeb->GetAndResetDiscAccessFlag();
    this->ThreadSetBootState(ts, !!(flags & BeebThreadReplaceFlag_Autoboot));

    ts->beeb->SetNVRAMChangedCallback(&BeebThread::ThreadHandleNVRAMChanged, this);

    // The new BBC is never copying. Either it came via
    // ThreadReplaceBeebFromState (and was newly created there), or it came from
    // the HardReset message and was newly created there.
    //
    // This could be a bit tidier, but hangs together well enough.
    ts->beeb_thread->m_is_copying.store(false, std::memory_order_release);

    //m_paused=false;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

#if BBCMICRO_TRACE
void BeebThread::ThreadStartTrace(ThreadState *ts) {
    ts->trace_state = BeebThreadTraceState_Waiting;

    bool any_instruction_condition = false;
    bool any_write_condition = false;

    switch (ts->trace_conditions.start) {
    default:
        ASSERT(false);
        [[fallthrough]];
    case BeebThreadStartTraceCondition_Immediate:
        // Start now.
        this->ThreadBeebStartTrace(ts);
        break;

    case BeebThreadStartTraceCondition_Reset:
    case BeebThreadStartTraceCondition_NextKeypress:
        // Wait for the condition...
        break;

    case BeebThreadStartTraceCondition_Instruction:
        any_instruction_condition = true;
        break;

    case BeebThreadStartTraceCondition_WriteAddress:
        any_write_condition = true;
        break;
    }

    //ts->beeb->SetInstructionTraceEventFn(nullptr,nullptr);

    switch (ts->trace_conditions.stop) {
    default:
        ASSERT(false);
        [[fallthrough]];
    case BeebThreadStopTraceCondition_ByRequest:
        // By request...
        break;

    case BeebThreadStopTraceCondition_BRK:
    case BeebThreadStopTraceCondition_OSWORD0:
    case BeebThreadStopTraceCondition_NumCycles:
        any_instruction_condition = true;
        break;

    case BeebThreadStopTraceCondition_WriteAddress:
        any_write_condition = true;
        break;
    }

    if (any_instruction_condition) {
        ts->beeb->AddHostInstructionCallback(&ThreadHandleTraceInstructionConditions, ts);
    } else {
        ts->beeb->RemoveHostInstructionCallback(&ThreadHandleTraceInstructionConditions, ts);
    }

    if (any_write_condition) {
        ts->beeb->AddHostWriteCallback(&ThreadHandleTraceWriteConditions, ts);
    } else {
        ts->beeb->RemoveHostWriteCallback(&ThreadHandleTraceWriteConditions, ts);
    }

    m_trace_stats = {};
    m_is_tracing.store(true, std::memory_order_release);

    this->SetLastTrace(nullptr);
}
#endif

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

#if BBCMICRO_TRACE
void BeebThread::ThreadBeebStartTrace(ThreadState *ts) {
    ts->trace_start_cycles = *ts->num_executed_cycles;
    ts->trace_state = BeebThreadTraceState_Tracing;
    ts->beeb->StartTrace(ts->trace_conditions.trace_flags, ts->trace_max_num_bytes);
}
#endif

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

#if BBCMICRO_TRACE
void BeebThread::ThreadStopTrace(ThreadState *ts) {
    ASSERT(ts->beeb);

    m_trace_stats = {};
    m_is_tracing.store(false, std::memory_order_release);

    std::shared_ptr<Trace> last_trace;
    ts->beeb->StopTrace(&last_trace);

    ts->trace_state = BeebThreadTraceState_None;
    ts->trace_conditions = TraceConditions();

    this->SetLastTrace(std::move(last_trace));
}
#endif

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

#if BBCMICRO_TRACE
void BeebThread::ThreadCancelTrace(ThreadState *ts) {
    this->ThreadStopTrace(ts);

    this->SetLastTrace(nullptr);
}
#endif

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

void BeebThread::ThreadSetKeyState(ThreadState *ts, BeebKey beeb_key, bool state) {
    ASSERT(!(beeb_key & 0x80));

    if (IsNumericKeypadKey(beeb_key) && !ts->beeb->HasNumericKeypad()) {
        // Ignore numeric keypad key for Model B.
    } else {
        // Always set the key flags as requested.
        m_real_key_states.SetState(beeb_key, state);

        // Apply fake meta key flags.
        switch (beeb_key) {
        case BeebKey_Shift:
            if (ts->boot) {
                state = true;
            } else if (ts->fake_shift_state == BeebMetaKeyState_On) {
                state = true;
            } else if (ts->fake_shift_state == BeebMetaKeyState_Off) {
                state = false;
            }
            break;

        case BeebKey_Ctrl:
            if (ts->fake_ctrl_state == BeebMetaKeyState_On) {
                state = true;
            } else if (ts->fake_ctrl_state == BeebMetaKeyState_Off) {
                state = false;
            }
            break;

        case BeebKey_CapsLock:
            if (ts->fake_func_state == BeebMetaKeyState_On) {
                state = true;
            } else if (ts->fake_func_state == BeebMetaKeyState_Off) {
                state = false;
            }
            break;

        default:
            if (ts->boot) {
                // this is recursive, but it only calls
                // ThreadSetKeyState for BeebKey_Shift, so it won't
                // end up here again...
                this->ThreadSetBootState(ts, false);
            } else {
                // no harm in skipping it.
            }
            break;
        }

        m_effective_key_states.SetState(beeb_key, state);
        ts->beeb->SetKeyState(beeb_key, state);

#if BBCMICRO_TRACE
        switch (ts->trace_conditions.start) {
        default:
            break;

        case BeebThreadStartTraceCondition_NextKeypress:
            if (m_is_tracing.load(std::memory_order_acquire)) {
                if (state) {
                    if (ts->trace_conditions.start_key < 0 || beeb_key == ts->trace_conditions.start_key) {
                        ts->trace_conditions.start = BeebThreadStartTraceCondition_Immediate;
                        this->ThreadBeebStartTrace(ts);
                    }
                }
            }
            break;

        case BeebThreadStartTraceCondition_Reset:
            if (beeb_key == BeebKey_Break && state) {
                // the trace will actually start once the CPU unhalts.
                this->ThreadBeebStartTrace(ts);
            }
            break;
        }
#endif
    }
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

void BeebThread::ThreadSetFakeMetaKeyStates(ThreadState *ts, BeebMetaKeyState shift_state, BeebMetaKeyState ctrl_state, BeebMetaKeyState func_state) {
    ts->fake_shift_state = shift_state;
    ts->fake_ctrl_state = ctrl_state;
    ts->fake_func_state = func_state;

    this->ThreadUpdateMetaKeyStates(ts);
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

void BeebThread::ThreadSetBootState(ThreadState *ts, bool state) {
    ts->boot = state;

    this->ThreadUpdateMetaKeyStates(ts);
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

void BeebThread::ThreadUpdateMetaKeyStates(ThreadState *ts) {
    this->ThreadSetKeyState(ts, BeebKey_Shift, m_real_key_states.GetState(BeebKey_Shift));

    // TODO: want this if? The relevant flags should always be Any when not Electron.
    if (ts->beeb->GetTypeID() == BBCMicroTypeID_Electron) {
        this->ThreadSetKeyState(ts, BeebKey_Ctrl, m_real_key_states.GetState(BeebKey_Ctrl));
        this->ThreadSetKeyState(ts, BeebKey_CapsLock, m_real_key_states.GetState(BeebKey_CapsLock));
    }
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

#if ENABLE_TAPE
void BeebThread::ThreadSetTape(ThreadState *ts, std::shared_ptr<const UEFReader> tape) {
    ts->beeb->SetTape(tape);

    m_tape = std::move(tape);
}
#endif

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

void BeebThread::ThreadSetDiscImage(ThreadState *ts, int drive, std::shared_ptr<DiscImage> disc_image) {
    ts->beeb->SetDiscImage(drive, disc_image);

    m_disc_images[drive] = disc_image;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

void BeebThread::ThreadStartPaste(ThreadState *ts, std::vector<uint8_t> text) {
    // No need to call paste_completion_fun - this is looked after elsewhere.

    ts->beeb->StartPaste(std::move(text));
    m_is_pasting.store(true, std::memory_order_release);
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

void BeebThread::ThreadMain(void) {
    ThreadState ts;

    {
        LockGuard<Mutex> lock(m_mutex);

        SetCurrentThreadNamef("BeebThread");

        ts.is_main_thread_ready = m_is_main_thread_ready;
        ts.beeb_thread = this;
        ts.msgs.SetMessageList(m_message_list);
        ts.timeline_event_lists = std::move(m_initial_timeline_event_lists);

        //ts.timeline_state.num_beeb_state_events = ts.timeline_event_lists.size();

        ts.total_num_events = 0;
        for (const TimelineEventList &list : ts.timeline_event_lists) {
            ts.total_num_events += 1 + list.events.size();
            m_timeline_beeb_state_events_copy.push_back(list.state_event);
        }

        if (!ts.timeline_event_lists.empty()) {
            ts.timeline_end_event.time_cycles.n = ts.timeline_event_lists.back().events.back().time_cycles.n;
        }

        this->ThreadCheckTimeline(&ts);

        ts.current_config = std::move(m_default_loaded_config);

        if (m_sound_device_id == 0) {
            // If no sound device, assume headless mode, so no speed limiting.
            //
            // TODO: should really be made to work ok if genuinely no sound device! But nobody has ever complained.
            ts.next_stop_cycles.n = ~(uint64_t)0;
            m_is_speed_limited.store(false, std::memory_order_release);
        }

        m_thread_state = &ts;
    }

    std::vector<SentMessage> messages;

    int handle_messages_reason;
    for (;;) {
        handle_messages_reason = -1;
        (void)handle_messages_reason;
    handle_messages:
        bool paused = false;
        if (!ts.beeb) {
            paused = true;
        } else if (!ts.is_main_thread_ready) {
            paused = true;
        } else {
#if BBCMICRO_DEBUGGER
            if (ts.beeb->DebugGetHaltReason() != BBCMicroHaltReason_None) {
                paused = true;
            }
#endif
        }

        const char *what;

        if (paused ||
            (m_is_speed_limited.load(std::memory_order_acquire) &&
             m_sound_device_id != 0 &&
             ts.next_stop_cycles.n <= ts.num_executed_cycles->n)) {
            PROFILE_SCOPE(PROFILER_COLOUR_ALICE_BLUE, "MQ Wait");
            rmt_ScopedCPUSample(MessageQueueWaitForMessage, 0);
            m_mq.ConsumerWaitForMessages(&messages);
            m_mq_waits_counter->Increment();
            what = "waited";
            (void)what;
        } else {
            // Don't add a PROFILE_SCOPE in this case - it generates zillions of
            // events, almost none of which are interesting, measurably
            // increasing the time it takes for PIX to load the trace.

            //PROFILE_SCOPE(PROFILER_COLOUR_ALICE_BLUE, "MQ Poll");
            m_mq.ConsumerPollForMessages(&messages);
            m_mq_polls_counter->Increment();
            what = "polled";
            (void)what;
        }

        CycleCount stop_cycles;

        //if(!messages.empty())
        {
            LockGuard<Mutex> lock(m_mutex);

            for (SentMessage &m : messages) {
                m_message_latency_timer_def->AddTicks(GetCurrentTickCount() - m.send_ticks);

                bool prepared = m.message->ThreadPrepare(&m.message, &m.completion_fun, &ts);
                if (!prepared) {
                    Message::CallCompletionFunFailure(std::move(m.completion_fun), BeebThreadCompletionFunResult_PrepareFailed, nullptr);
                    continue;
                }

                if (!m.message) {
                    // Message was discarded, probably due to being redundant.
                    // But ThreadPrepare returned true, so it's all good!
                    Message::CallCompletionFunSuccess(std::move(m.completion_fun));
                } else {
                    m.message->ThreadHandle(&m.completion_fun, &ts);

                    Message::CallCompletionFunSuccess(std::move(m.completion_fun));

                    if (ts.timeline_mode == BeebThreadTimelineMode_Record) {
                        ASSERT(!ts.timeline_event_lists.empty());
                        TimelineEvent event{*ts.num_executed_cycles, std::move(m.message)};
                        ts.timeline_event_lists.back().events.emplace_back(std::move(event));
                        ++ts.total_num_events;
                    }
                }

                if (ts.stop) {
                    goto done;
                }
            }

            messages.clear();

            if (!ts.beeb) {
                // No point carrying on with the other stuff if there's
                // currently no emulated beeb.
                continue;
            }

            stop_cycles = ts.next_stop_cycles;

            uint32_t clone_impediments = ts.beeb->GetCloneImpediments();

            m_clone_impediments.store(clone_impediments, std::memory_order_release);
            m_update_flags.store(ts.beeb->GetUpdateFlags(), std::memory_order_release);

            bool can_record = false;

            // Update ThreadState timeline stuff.
            switch (ts.timeline_mode) {
            case BeebThreadTimelineMode_None:
                can_record = clone_impediments == 0;
                break;

            case BeebThreadTimelineMode_Record:
                {
                    ASSERT(!ts.timeline_event_lists.empty());
                    ts.timeline_end_event.time_cycles = *ts.num_executed_cycles;

                    const TimelineEventList *list = &ts.timeline_event_lists.back();

                    ASSERT(ts.num_executed_cycles->n >= list->state_event.time_cycles.n);
                    if (ts.num_executed_cycles->n - list->state_event.time_cycles.n >= TIMELINE_SAVE_STATE_FREQUENCY_CYCLES.n) {
                        if (list->events.empty()) {
                            // There have been no events since the last save
                            // event. Don't bother saving a new one.
                        } else {
                            if (!this->ThreadRecordSaveState(&ts, true)) {
                                // ugh, something went wrong :(
                                this->ThreadStopRecording(&ts);
                                ts.msgs.e.f("Internal error - failed to save state.\n");
                            }
                        }
                    }
                }
                break;

            case BeebThreadTimelineMode_Replay:
                {
                    const TimelineEvent *next_event = this->ThreadGetNextReplayEvent(&ts);
                    LOGF(REPLAY, "next_event: %" PRIu64 "; num executed: %" PRIu64 "\n", next_event->time_cycles.n, ts.num_executed_cycles->n);
                    ASSERT(ts.num_executed_cycles->n <= next_event->time_cycles.n);
                    if (ts.num_executed_cycles->n == next_event->time_cycles.n) {
                        if (!!next_event->message) {
                            LOGF(REPLAY, "handle event: %" PRIu64 "\n", next_event->time_cycles.n);
                            next_event->message->ThreadHandle(nullptr, &ts);
                            this->ThreadNextReplayEvent(&ts);
                            next_event = this->ThreadGetNextReplayEvent(&ts);
                            LOGF(REPLAY, "new next_event: %" PRIu64 "\n", next_event->time_cycles.n);
                        } else {
                            // end of timeline
                            this->ThreadStopReplay(&ts);
                        }
                    }

                    if (next_event->time_cycles.n < stop_cycles.n) {
                        stop_cycles = next_event->time_cycles;
                        LOGF(REPLAY, "stop cycles: %" PRIu64 "\n", stop_cycles.n);
                    }
                }
                break;
            }

            if (m_is_pasting) {
                if (!ts.beeb->IsPasting()) {
                    m_is_pasting.store(false, std::memory_order_release);

                    ThreadCallSharedCompletionFunSuccess(&ts, std::move(ts.paste_completion_fun));
                }
            }

            // TODO - can ts.beeb actually ever be null? I can't remember...
            if (ts.beeb) {
                m_leds.fetch_or(ts.beeb->GetLEDs() | LEDS_UPDATED, std::memory_order_acq_rel);

#if BBCMICRO_TRACE
                ts.beeb->GetTraceStats(&m_trace_stats);
#endif
                m_printer_data_size_bytes.store(m_printer_buffer.GetDataSizeBytes(), std::memory_order_release);
            }

            if (ts.boot) {
                if (ts.beeb->GetAndResetDiscAccessFlag()) {
                    this->ThreadSetBootState(&ts, false);
                }
            }

            {
                LockGuard<Mutex> lock2(m_timeline_state_mutex);

                m_timeline_state.mode = ts.timeline_mode;

                m_timeline_state.num_beeb_state_events = ts.timeline_event_lists.size();

                if (m_timeline_state.num_beeb_state_events == 0) {
                    m_timeline_state.begin_cycles = {0};
                    m_timeline_state.end_cycles = {0};
                } else {
                    m_timeline_state.begin_cycles = ts.timeline_event_lists[0].state_event.time_cycles;
                    m_timeline_state.end_cycles = ts.timeline_end_event.time_cycles;
                }

                m_timeline_state.current_cycles = *ts.num_executed_cycles;
                m_timeline_state.num_events = ts.total_num_events;
                m_timeline_state.can_record = can_record;
                m_timeline_state.clone_impediments = clone_impediments;
            }

#if BBCMICRO_DEBUGGER
            {
                LockGuard<Mutex> lock2(m_beeb_state_mutex);

                m_beeb_state = ts.beeb->DebugGetState();
                m_beeb_debug_state = ts.beeb->GetDebugState();
                if (!!m_beeb_debug_state) {
                    m_debug_halt_reason.store(m_beeb_debug_state->halt_reason, std::memory_order_release);
                } else {
                    m_debug_halt_reason.store(BBCMicroHaltReason_None, std::memory_order_release);
                }
                m_update_mfn_data = ts.beeb->GetUpdateMFnData();
            }
#endif

            for (size_t i = 0; i < ts.completion_timeouts.size(); ++i) {
                CompletionTimeout *timeout = &ts.completion_timeouts[i];

                if (ts.num_executed_cycles->n < timeout->absolute_cycles.n) {
                    // Future timeouts are in the future, so don't keep looking.
                    //
                    // If the list is currently out of order, no problem - it'll get dealt with soon enough. The timeouts are approximate.
                    break;
                }

                ThreadCallSharedCompletionFunFailure(&ts,
                                                     std::move(timeout->shared_completion_fun),
                                                     BeebThreadCompletionFunResult_TimedOut,
                                                     strprintf("timed out after ~%.1f emulated seconds", timeout->relative_seconds).c_str());
            }

            if (ts.update_callbacks) {
                ThreadUpdateCallbacks(&ts);
            }
        }

        if (!paused && stop_cycles.n > ts.num_executed_cycles->n) {
            ts.beeb->SetShowCursor(m_show_cursor.load(std::memory_order_acquire));
            ts.beeb->OptionalLowFrequencyUpdate();

            ASSERT(ts.beeb);

            CycleCount num_cycles = {stop_cycles.n - ts.num_executed_cycles->n};
            if (num_cycles.n > RUN_CYCLES.n) {
                num_cycles.n = RUN_CYCLES.n;
            }

            VideoDataUnit *va, *vb;
            size_t num_va, num_vb;
            size_t num_video_units = (size_t)(num_cycles.n >> RSHIFT_CYCLE_COUNT_TO_2MHZ);
            if (!m_video_output.GetProducerBuffers(&va, &num_va, &vb, &num_vb)) {
                handle_messages_reason = 0;
                (void)handle_messages_reason;
                goto handle_messages;
            }

            if (num_va + num_vb > num_video_units) {
                if (num_va > num_video_units) {
                    num_va = num_video_units;
                    num_vb = 0;
                } else {
                    num_vb = num_video_units - num_va;
                }
            }

            size_t num_sound_units = (size_t)((num_va + num_vb + (1 << LSHIFT_SOUND_CLOCK_TO_CYCLE_COUNT) - 1) >> RSHIFT_CYCLE_COUNT_TO_SOUND_CLOCK);

            SoundDataUnit *sa, *sb;
            size_t num_sa, num_sb;
            if (!m_sound_output.GetProducerBuffers(&sa, &num_sa, &sb, &num_sb)) {
                handle_messages_reason = 1;
                (void)handle_messages_reason;
                goto handle_messages;
            }

            if (num_sa + num_sb < num_sound_units) {
                handle_messages_reason = 2;
                (void)handle_messages_reason;
                goto handle_messages;
            }

            SoundDataUnit *sunit = sa;
            SoundDataUnit *sunit_end = sa + num_sa;
            bool sunits_a = true;

            if (num_va + num_vb > 0) {
                PROFILE_SCOPE(PROFILER_COLOUR_BLUE, "Beeb Update");
                rmt_ScopedCPUSample(BeebUpdate, 0);

                VideoDataUnit *vunit = va;
                VideoDataUnit *vunit_end = va + num_va;
                bool vunits_a = true;
                size_t num_vunits = 0;

                UniqueLock<Mutex> lock(m_mutex);

                for (;;) {
#if BBCMICRO_DEBUGGER
                    if (ts.beeb->DebugGetHaltReason() != BBCMicroHaltReason_None) {
                        break;
                    }
#endif

                    uint32_t update_result = ts.beeb->Update(vunit, sunit);

                    if (update_result & BBCMicroUpdateResultFlag_VideoUnit) {
                        ++vunit;
                        ++num_vunits;
                        if (vunit == vunit_end) {
                            if (vunits_a && num_vb > 0) {
                                vunit = vb;
                                vunit_end = vb + num_vb;
                                vunits_a = false;
                            } else {
                                break;
                            }
                        }
                    }

                    if (update_result & BBCMicroUpdateResultFlag_AudioUnit) {
                        PROFILE_MARKER(PROFILER_COLOUR_MEDIUM_VIOLET_RED, "AudioUnit");

                        ++sunit;

                        m_sound_output.Produce(1);

                        if (sunit == sunit_end) {
                            if (sunits_a && num_sb > 0) {
                                sunit = sb;
                                sunit_end = sb + num_sb;
                                sunits_a = false;
                            } else {
                                break;
                            }
                        }
                    }
                }

                m_video_output.Produce(num_vunits);
            }

            // It's a bit dumb having multiple copies.
            m_num_cycles.store(*ts.num_executed_cycles, std::memory_order_release);
        }

        if (m_sound_device_id == 0) {
            // Must be headless mode. Consume all produced data.
            const SoundDataUnit *sa, *sb;
            size_t na, nb;
            if (m_sound_output.GetConsumerBuffers(&sa, &na, &sb, &nb)) {
                m_sound_output.Consume(na + nb);
            }
        }
    }
done:
    {
        LockGuard<Mutex> lock(m_mutex);

        m_thread_state = nullptr;

        delete ts.beeb;
        ts.beeb = nullptr;
    }
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

void BeebThread::SetVolume(float *scale_var, float db, bool mute) {
    if (db > MAX_DB) {
        db = MAX_DB;
    }

    if (db < MIN_DB) {
        db = MIN_DB;
    }

    {
        AudioDeviceLock lock(m_sound_device_id);

        if (mute) {
            *scale_var = 0.f;
        } else {
            *scale_var = powf(10.f, db / 20.f);
        }
    }
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

bool BeebThread::ThreadRecordSaveState(ThreadState *ts, bool user_initiated) {
    this->ThreadCheckTimeline(ts);

    const BBCMicroUniqueState *beeb_state = ts->beeb->GetCloneableUniqueState();
    if (!beeb_state) {
        return false;
    }

    auto message = std::make_shared<BeebStateMessage>(std::make_shared<BeebState>(*beeb_state),
                                                      user_initiated);

    CycleCount time = *ts->num_executed_cycles;

    TimelineEventList list;
    list.state_event = {time, std::move(message)};

    m_timeline_beeb_state_events_copy.push_back(list.state_event);

    ts->timeline_event_lists.push_back(std::move(list));

    ++ts->total_num_events;

    this->ThreadCheckTimeline(ts);

    return true;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

void BeebThread::ThreadStopRecording(ThreadState *ts) {
    ts->timeline_end_event.time_cycles = *ts->num_executed_cycles;
    ts->timeline_mode = BeebThreadTimelineMode_None;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

void BeebThread::ThreadClearRecording(ThreadState *ts) {
    this->ThreadCheckTimeline(ts);

    this->ThreadStopRecording(ts);

    ts->timeline_event_lists.clear();
    ts->total_num_events = 0;
    m_timeline_beeb_state_events_copy.clear();

    this->ThreadCheckTimeline(ts);
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

void BeebThread::ThreadCheckTimeline(ThreadState *ts) {
    size_t num_events = 0;

    size_t num_event_lists = ts->timeline_event_lists.size();
    ASSERT(num_event_lists == m_timeline_beeb_state_events_copy.size());
    if (num_event_lists > 0) {
        const TimelineEventList *pe = nullptr;
        for (size_t i = 0; i < num_event_lists; ++i) {
            const TimelineEventList *e = &ts->timeline_event_lists[i];

            ASSERT(e->state_event.time_cycles.n == m_timeline_beeb_state_events_copy[i].time_cycles.n);
            ASSERT(e->state_event.message == m_timeline_beeb_state_events_copy[i].message);
            ASSERT(e->state_event.time_cycles.n == e->state_event.message->GetBeebState()->cycle_count.n);

            num_events += 1 + e->events.size();

            if (pe) {
                ASSERT(e->state_event.time_cycles.n >= pe->state_event.time_cycles.n);

                for (size_t j = 0; j < pe->events.size(); ++j) {
                    ASSERT(pe->events[j].time_cycles.n <= e->state_event.time_cycles.n);
                }
            }

            for (size_t j = 0; j < e->events.size(); ++j) {
                ASSERT(e->events[j].time_cycles.n >= e->state_event.time_cycles.n);
                if (j > 0) {
                    ASSERT(e->events[j].time_cycles.n >= e->events[j - 1].time_cycles.n);
                }
            }

            pe = e;
        }

        if (pe->events.empty()) {
            ASSERT(ts->timeline_end_event.time_cycles.n >= pe->state_event.time_cycles.n);
        } else {
            ASSERT(ts->timeline_end_event.time_cycles.n >= pe->events.back().time_cycles.n);
        }
        ASSERT(!ts->timeline_end_event.message);
    }

    // Don't check m_timeline_state - it's normal for it to be out of date. It's
    // updated in the ThreadMain loop so the UI can query it.

    //ASSERT(m_timeline_state.num_events == num_events);
    (void)num_events;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

template <class T>
static void AddCallback(std::vector<std::shared_ptr<T>> *callbacks, std::shared_ptr<T> &&callback) {
    if (std::find(callbacks->begin(), callbacks->end(), callback) == callbacks->end()) {
        callbacks->push_back(std::move(callback));
    }
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

template <class T>
static void RemoveCallback(std::vector<std::shared_ptr<T>> *callbacks, const std::shared_ptr<T> &callback) {
    std::replace(callbacks->begin(), callbacks->end(), callback, std::shared_ptr<T>());
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

void BeebThread::ThreadAddOSWORD0Callback(ThreadState *ts, std::shared_ptr<OSWORD0Callback> callback) {
    AddCallback(&ts->osword_0_callbacks, std::move(callback));

    ThreadUpdateInstructionCallbacks(ts);
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

void BeebThread::ThreadRemoveOSWORD0Callback(ThreadState *ts, const std::shared_ptr<OSWORD0Callback> &callback) {
    RemoveCallback(&ts->osword_0_callbacks, callback);

    ThreadUpdateInstructionCallbacks(ts); // TODO: Currently a no-op in this situation, but, maybe one day that'll change?
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

void BeebThread::ThreadAddOSWRCHCallback(ThreadState *ts, std::shared_ptr<OSWRCHCallback> callback) {
    AddCallback(&ts->oswrch_callbacks, std::move(callback));

    ThreadUpdateInstructionCallbacks(ts);
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

void BeebThread::ThreadRemoveOSWRCHCallback(ThreadState *ts, const std::shared_ptr<OSWRCHCallback> &callback, bool success) {
    RemoveCallback(&ts->oswrch_callbacks, callback);

    if (callback) {
        callback->ThreadCallbackWasRemoved(success);
    }

    ThreadUpdateInstructionCallbacks(ts); // TODO: Currently a no-op in this situation, but, maybe one day that'll change?
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

void BeebThread::ThreadAddBRKCallback(ThreadState *ts, std::shared_ptr<BRKCallback> callback) {
    AddCallback(&ts->brk_callbacks, std::move(callback));

    ThreadUpdateInstructionCallbacks(ts);
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

void BeebThread::ThreadRemoveBRKCallback(ThreadState *ts, const std::shared_ptr<BRKCallback> &callback) {
    RemoveCallback(&ts->brk_callbacks, callback);

    if (callback) {
        callback->ThreadCallbackWasRemoved(true);
    }

    ThreadUpdateInstructionCallbacks(ts);
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

void BeebThread::ThreadAddCompletionTimeout(ThreadState *ts, std::shared_ptr<Message::CompletionFun> shared_completion_fun, double timeout_relative_seconds) {
    {
        CompletionTimeout timeout;

        timeout.absolute_cycles = {ts->num_executed_cycles->n + (uint64_t)timeout_relative_seconds * CYCLES_PER_SECOND};
        timeout.relative_seconds = timeout_relative_seconds;
        timeout.shared_completion_fun = std::move(shared_completion_fun);

        ts->completion_timeouts.push_back(std::move(timeout));
    }

    ts->update_callbacks = true;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

void BeebThread::ThreadDeleteTimelineState(ThreadState *ts,
                                           const std::shared_ptr<const BeebState> &state) {
    this->ThreadCheckTimeline(ts);

    size_t index;
    if (!this->ThreadFindTimelineEventListIndexByBeebState(ts, &index, state)) {
        return;
    }

    TimelineEventList *list = &ts->timeline_event_lists[index];

    if (index == 0) {
        // This list's events are going away.
        ASSERT(ts->total_num_events >= list->events.size());
        ts->total_num_events -= list->events.size();
    } else {
        // Join events to previous state.
        TimelineEventList *prev = list - 1;
        prev->events.insert(prev->events.end(),
                            std::make_move_iterator(list->events.begin()),
                            std::make_move_iterator(list->events.end()));
    }

    // Account for removal of this state.
    ASSERT(ts->total_num_events > 0);
    --ts->total_num_events;

    // Remove.
    m_timeline_beeb_state_events_copy.erase(m_timeline_beeb_state_events_copy.begin() + (ptrdiff_t)index);
    ts->timeline_event_lists.erase(ts->timeline_event_lists.begin() + (ptrdiff_t)index);

    this->ThreadCheckTimeline(ts);
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

void BeebThread::ThreadTruncateTimeline(ThreadState *ts,
                                        const std::shared_ptr<const BeebState> &state) {
    this->ThreadCheckTimeline(ts);

    size_t index;
    if (!this->ThreadFindTimelineEventListIndexByBeebState(ts, &index, state)) {
        return; // Umm...
    }

    TimelineEventList *list = &ts->timeline_event_lists[index];

    // Account for removal of this state's events.
    ASSERT(ts->total_num_events >= list->events.size());
    ts->total_num_events -= list->events.size();

    // Account for removal of subsequent states and their events.
    for (size_t i = index + 1; i < ts->timeline_event_lists.size(); ++i) {
        ASSERT(ts->total_num_events >= 1 + ts->timeline_event_lists[i].events.size());
        ts->total_num_events -= 1 + ts->timeline_event_lists[i].events.size();
    }

    // Remove this state's events.
    list->events.clear();

    // Remove subsequent states.
    ts->timeline_event_lists.erase(ts->timeline_event_lists.begin() + (ptrdiff_t)index + 1,
                                   ts->timeline_event_lists.end());

    // The given state is now the end of the timeline.
    ts->timeline_end_event.time_cycles = list->state_event.time_cycles;

    // Truncate the copy list as well.
    m_timeline_beeb_state_events_copy.erase(m_timeline_beeb_state_events_copy.begin() + (ptrdiff_t)index + 1,
                                            m_timeline_beeb_state_events_copy.end());

    this->ThreadCheckTimeline(ts);
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

bool BeebThread::ThreadFindTimelineEventListIndexByBeebState(ThreadState *ts,
                                                             size_t *index,
                                                             const std::shared_ptr<const BeebState> &state) {
    this->ThreadCheckTimeline(ts);

    size_t n = ts->timeline_event_lists.size();
    ASSERT(n < PTRDIFF_MAX);

    for (size_t i = 0; i < n; ++i) {
        if (ts->timeline_event_lists[i].state_event.message->GetBeebState() == state) {
            *index = i;
            return true;
        }
    }

    return false;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

const BeebThread::TimelineEvent *BeebThread::ThreadGetNextReplayEvent(ThreadState *ts) {
    ASSERT(ts->timeline_mode == BeebThreadTimelineMode_Replay);

    ASSERT(ts->timeline_replay_list_index <= ts->timeline_event_lists.size());
    if (ts->timeline_replay_list_index == ts->timeline_event_lists.size()) {
        // Next event is the end event.
        return &ts->timeline_end_event;
    } else {
        const TimelineEventList *list = &ts->timeline_event_lists[ts->timeline_replay_list_index];
        ASSERT(ts->timeline_replay_list_event_index < list->events.size());
        return &list->events[ts->timeline_replay_list_event_index];
    }
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

void BeebThread::ThreadNextReplayEvent(ThreadState *ts) {
    ASSERT(ts->timeline_mode == BeebThreadTimelineMode_Replay);
    ASSERT(ts->timeline_replay_list_index < ts->timeline_event_lists.size());

    LOGF(REPLAY, "%s: before: list index=%zu/%zu, event index=%zu/%zu\n",
         __func__,
         ts->timeline_replay_list_index, ts->timeline_event_lists.size(),
         ts->timeline_replay_list_event_index, ts->timeline_event_lists[ts->timeline_replay_list_index].events.size());

    ++ts->timeline_replay_list_event_index;
    ASSERT(ts->timeline_replay_list_event_index <= ts->timeline_event_lists[ts->timeline_replay_list_index].events.size());
    if (ts->timeline_replay_list_event_index == ts->timeline_event_lists[ts->timeline_replay_list_index].events.size()) {
        ts->timeline_replay_list_event_index = 0;
        while (++ts->timeline_replay_list_index < ts->timeline_event_lists.size() &&
               ts->timeline_event_lists[ts->timeline_replay_list_index].events.empty()) {
        }
    }

    LOGF(REPLAY, "%s: after: list index=%zu, event index=%zu\n",
         __func__,
         ts->timeline_replay_list_index,
         ts->timeline_replay_list_event_index);
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

void BeebThread::ThreadStopReplay(ThreadState *ts) {
    ts->timeline_mode = BeebThreadTimelineMode_None;

    if (!!ts->timeline_replay_old_state) {
        this->ThreadReplaceBeebFromState(ts, ts->timeline_replay_old_state, 0);
        ts->timeline_replay_old_state.reset();
    }
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

template <class T>
static void RemoveNulls(std::vector<T> *callbacks) {
    callbacks->erase(std::remove(callbacks->begin(),
                                 callbacks->end(),
                                 nullptr),
                     callbacks->end());
}

void BeebThread::ThreadUpdateCallbacks(ThreadState *ts) {
    for (std::shared_ptr<OSWORD0Callback> &callback : ts->osword_0_callbacks) {
        if (callback) {
            if (!callback->ThreadIsStillRelevant()) {
                callback.reset();
            }
        }
    }

    for (std::shared_ptr<OSWRCHCallback> &callback : ts->oswrch_callbacks) {
        if (callback) {
            if (!callback->ThreadIsStillRelevant()) {
                callback.reset();
            }
        }
    }

    // Completion timeouts can be inspected.
    std::vector<CompletionTimeout>::iterator it = ts->completion_timeouts.begin();
    while (it != ts->completion_timeouts.end()) {
        if (!it->shared_completion_fun) {
            it = ts->completion_timeouts.erase(it);
        } else {
            ++it;
        }
    }

    // Remove piled-up nulls from the lists.
    RemoveNulls(&ts->osword_0_callbacks);
    RemoveNulls(&ts->oswrch_callbacks);
    RemoveNulls(&ts->brk_callbacks);

    // Not really ideal, but this whole business does not promise to be cheap.
    std::sort(ts->completion_timeouts.begin(),
              ts->completion_timeouts.end(),
              [](const CompletionTimeout &a, const CompletionTimeout &b) -> bool {
                  return a.absolute_cycles.n < b.absolute_cycles.n;
              });

    ThreadUpdateInstructionCallbacks(ts);

    // it's ok to call if update_callbacks is false on entry. It always ends up false on exit.
    ts->update_callbacks = false;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

void BeebThread::ThreadUpdateInstructionCallback(ThreadState *ts, bool empty, bool (*instruction_fn)(const BBCMicro *, const M6502 *, void *)) {
    if (empty) {
        ts->beeb->RemoveHostInstructionCallback(instruction_fn, ts);
    } else {
        ts->beeb->AddHostInstructionCallback(instruction_fn, ts);
    }
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

void BeebThread::ThreadUpdateInstructionCallbacks(ThreadState *ts) {
    ThreadUpdateInstructionCallback(ts, ts->osword_0_callbacks.empty(), &BeebThread::ThreadHandleOSWORD0Callbacks);
    ThreadUpdateInstructionCallback(ts, ts->oswrch_callbacks.empty(), &BeebThread::ThreadHandleOSWRCHCallbacks);
    ThreadUpdateInstructionCallback(ts, ts->brk_callbacks.empty(), &BeebThread::ThreadHandleBRKCallbacks);
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

void BeebThread::ThreadCallSharedCompletionFunSuccess(ThreadState *ts, std::shared_ptr<Message::CompletionFun> &&completion_fun) {
    if (!!completion_fun) {
        Message::CallCompletionFunSuccess(std::move(*completion_fun));
        completion_fun.reset();

        ts->update_callbacks = true;
    }
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

void BeebThread::ThreadCallSharedCompletionFunFailure(ThreadState *ts, std::shared_ptr<Message::CompletionFun> &&completion_fun, BeebThreadCompletionFunResult result, const char *text) {
    ASSERT(result != BeebThreadCompletionFunResult_Success);

    if (!!completion_fun) {
        Message::CallCompletionFunFailure(std::move(*completion_fun), result, text);
        completion_fun.reset();

        ts->update_callbacks = true;
    }
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

void BeebThread::SetLastTrace(std::shared_ptr<Trace> last_trace) {
    LockGuard<Mutex> lock(m_last_trace_mutex);

    m_last_trace = std::move(last_trace);
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

void BeebThread::ThreadHandleNVRAMChanged(BBCMicro *m, void *context) {
    (void)m;
    auto beeb_thread = (BeebThread *)context;

    if (beeb_thread->m_thread_state->timeline_mode == BeebThreadTimelineMode_None) {
        // Update thread's copy of the config too.
        //
        // Don't bother updating the thread state's BeebLoadedConfig. Its copy of the data was already used to initialise the current Beeb state. Next reset, it'll be overwritten, possibly by m_config.
        //
        // m_mutex is already locked when this callback is called.
        beeb_thread->m_config.nvram = m->GetNVRAM();

        beeb_thread->m_nvram_changed.store(true, std::memory_order_release);
    } else {
        // TODO maybe tweak this later...?
    }
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////
