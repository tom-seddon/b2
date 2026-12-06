#include <shared/system.h>
#include "debugger.h"
#include "commands.h"
#include <SDL.h>
#include "SettingsUI.h"
#include <inttypes.h>

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

static CommandTable2 g_disassembly_table("disassembly_window", "Disassembly Window", BBCMICRO_DEBUGGER);
static Command2 g_toggle_track_pc_command = Command2(&g_disassembly_table, "toggle_track_pc", "Track PC").WithShortcut(SDLK_t);
static Command2 g_toggle_show_labels_command = Command2(&g_disassembly_table, "toggle_show_symbols", "Show Symbols").WithShortcut(SDLK_l);
static Command2 g_back_command = Command2(&g_disassembly_table, "back", "Back").WithShortcut(SDLK_BACKSPACE);
static Command2 g_up_command = Command2(&g_disassembly_table, "up", "Up").WithShortcut(SDLK_UP);
static Command2 g_down_command = Command2(&g_disassembly_table, "down", "Down").WithShortcut(SDLK_DOWN);
static Command2 g_page_up_command = Command2(&g_disassembly_table, "page_up", "Page Up").WithShortcut(SDLK_PAGEUP);
static Command2 g_page_down_command = Command2(&g_disassembly_table, "page_down", "Page Down").WithShortcut(SDLK_PAGEDOWN);
static Command2 g_step_over_command = Command2(&g_disassembly_table, "step_over", "Step Over").WithShortcut(SDLK_F10);
static Command2 g_step_in_command = Command2(&g_disassembly_table, "step_in", "Step In").WithShortcut(SDLK_F11);

static CommandTable2 g_6502_table("_6502_window", "6502 Window", BBCMICRO_DEBUGGER);
static Command2 g_reset_relative_cycles_command = Command2(&g_6502_table, "reset_relative_cycles", "Reset").WithExtraText("Relative cycles");
static Command2 g_toggle_reset_relative_cycles_on_breakpoint_command = Command2(&g_6502_table, "toggle_reset_relative_cycles_on_breakpoint", "Reset on breakpoint").WithExtraText("Relative cycles").WithTick();

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

#if BBCMICRO_DEBUGGER

#include "json.h"
#include "joysticks.h"
#include <shared/file_io.h>
#include <shared/strings.h>
#include <beeb/DiscImage.h>
#include <beeb/scsi.h>
#include <beeb/HardDiskImage.h>
#include "SymbolTable.h"
#include <shared/path.h>
#include "dear_imgui.h"
#include "BeebWindow.h"
#include "BeebThread.h"
#include <shared/log.h>
#include <dear_imgui_hex_editor.h>
#include <inttypes.h>
#include "misc.h"
#include "load_save.h"
#include <algorithm>
#include <bitset>
#include <beeb/uef.h>

// Ugh, ugh, ugh.
#ifdef __GNUC__
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wsign-conversion"
#pragma GCC diagnostic ignored "-Wswitch"
#pragma GCC diagnostic ignored "-Wunused-parameter"
#pragma GCC diagnostic ignored "-Wformat"
#endif
#include <imgui_memory_editor.h>
#ifdef __GNUC__
#pragma GCC diagnostic pop
#endif

#include <unordered_map>
#include <algorithm>

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

#define BOOL_STR_ON_OFF(X) ((X) ? "on" : "off")

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

LOG_TAGGED_DEFINE(DBG, "debugger", "DBG   ", &log_printer_stdout_and_debugger, true);

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

const Guid SAVE_MEMORY_SELECTOR_GUID{0x43, 0xB8, 0xD1, 0x9F, 0x52, 0x13, 0x42, 0x21, 0x92, 0x0A, 0x83, 0xAF, 0x96, 0xD6, 0x69, 0x9D};

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

// The tables apply to both BBC and Electron.
static const char *const COLOUR_NAMES[] = {
    "Black",
    "Red",
    "Green",
    "Yellow",
    "Blue",
    "Magenta",
    "Cyan",
    "White",
};

static const ImVec4 COLOUR_COLOURS[] = {
    {0.f, 0.f, 0.f, 1.f},
    {1.f, 0.f, 0.f, 1.f},
    {0.f, 1.f, 0.f, 1.f},
    {1.f, 1.f, 0.f, 1.f},
    {0.f, 0.f, 1.f, 1.f},
    {1.f, 0.f, 1.f, 1.f},
    {0.f, 1.f, 1.f, 1.f},
    {1.f, 1.f, 1.f, 1.f},
};

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

static const char *g_hex;
static const char *g_bin;

static const std::string STRING_EMPTY;
static const std::string STRING_1_SPACE = " ";
static std::vector<std::string> g_byte_strings_bbc, g_byte_strings_escaped;

static bool InitByteStrings() {
    g_byte_strings_bbc.resize(256);
    g_byte_strings_escaped.resize(256);
    for (uint8_t value = 32; value < 127; ++value) {
        std::string *bbc = &g_byte_strings_bbc[value], *escaped = &g_byte_strings_escaped[value];

        std::string ch;
        if (value == '`') {
            ch = POUND_SIGN_UTF8;
        } else {
            ch = std::string(1, (char)value);
        }

        *bbc = ch;
        *escaped = "'" + ch + "'";
    }

    // TODO should there be a default representation for the other values?

    return true;
}

static const bool g_call_InitByteStrings = InitByteStrings();

static const std::string *GetByteString(const std::vector<std::string> &byte_strings, uint8_t value, const std::string *default_unprintable) {
    if (value >= 32 && value < 127) {
        return &byte_strings[value];
    } else {
        return default_unprintable;
    }
}

static const std::string *GetByteStringBBC(uint8_t value, const std::string *default_unprintable = &STRING_EMPTY) {
    return GetByteString(g_byte_strings_bbc, value, default_unprintable);
}

static const std::string *GetByteStringEscaped(uint8_t value, const std::string *default_unprintable = &STRING_EMPTY) {
    return GetByteString(g_byte_strings_escaped, value, default_unprintable);
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

struct FnName {
    std::string name;
    std::vector<const char *> names;
};

static std::unordered_map<M6502Fn, FnName> g_name_by_6502_fn;

static const char *GetFnName(M6502Fn fn) {
    if (!fn) {
        return "NULL";
    } else {
        if (g_name_by_6502_fn.empty()) {
            M6502_ForEachFn([](const char *name, M6502Fn fn, void *) {
                g_name_by_6502_fn[fn].names.push_back(name);
            },
                            nullptr);

            for (auto &&it : g_name_by_6502_fn) {
                for (const char *name : it.second.names) {
                    if (!it.second.name.empty()) {
                        it.second.name += "/";
                    }

                    it.second.name += name;
                }
            }
        }

        auto it = g_name_by_6502_fn.find(fn);
        if (it == g_name_by_6502_fn.end()) {
            return "?";
        } else {
            return it->second.name.c_str();
        }
    }
}

static bool ParseAddress(uint16_t *addr_ptr,
                         uint32_t *dso_ptr,
                         const std::shared_ptr<const BBCMicroType> &type,
                         const char *text,
                         const SymbolTable *symbol_table = nullptr) {
    uint32_t dso = 0;
    uint16_t addr;
    const char *ep;

    // Check if this looks like a symbol name first (starts with letter or underscore)
    if (symbol_table && text[0] != '\0' && (isalpha(text[0]) || text[0] == '_')) {
        // Trim whitespace from input text
        std::string symbol_name = text;
        size_t start = symbol_name.find_first_not_of(" \t\r\n");
        if (start == std::string::npos) {
            return false; // Only whitespace
        }
        size_t end = symbol_name.find_last_not_of(" \t\r\n");
        symbol_name = symbol_name.substr(start, end - start + 1);

        if (!symbol_table->GetAddressForSymbol(&addr, &dso, type, symbol_name)) {
            return false;
        }

        ep = text + strlen(text);
    } else {
        // Try numeric parsing
        bool numeric_parse_success = GetUInt16FromString(&addr, text, 0, &ep);

        if (!numeric_parse_success) {
            return false;
        }
    }

    if (!isspace(*ep) && *ep != 0) {
        if (*ep != ADDRESS_SUFFIX_SEPARATOR) {
            return false;
        }

        if (!ParseAddressSuffix(&dso, type, ep + 1, nullptr)) {
            return false;
        }
    }

    *addr_ptr = addr;

    // The fixed bits are the ones that are fixed for the calling window, and
    // can't be overridden.
    static const uint32_t dso_fixed_bits_mask = BBCMicroDebugStateOverride_Parasite;
    if ((dso & ~dso_fixed_bits_mask) != 0) {
        *dso_ptr = (dso & ~dso_fixed_bits_mask) | (*dso_ptr & dso_fixed_bits_mask);
    }

    return true;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

static void ImGuiByteValue(const char *name, uint8_t value) {
    ImGui::Text("%s: %3d %3uu (%s%02x) (%s%s)", name, (int8_t)value, value, g_hex, value, g_bin, BINARY_BYTE_STRINGS[value]);
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

class RevealTargetUI;

class DebugUI : public SettingsUI {
  public:
    struct DebugBigPage {
        bool valid = false;
        BBCMicro::ReadOnlyBigPage bp;
        uint8_t host_io_flags = HostIOFlag_NoIO;

        // ...any more???
    };

    using SettingsUI::SettingsUI;

    bool OnClose() override;

    void DoImGui() override final;

    void SetBeebWindow(BeebWindow *beeb_window);

    uint32_t GetDebugStateOverrides() const;
    void SetDebugStateOverrides(uint32_t dso);

  protected:
    BeebWindow *m_beeb_window = nullptr;
    std::shared_ptr<BeebThread> m_beeb_thread;

    // The DSO has overrides for any paging state overridden using the paging
    // widget at the top of the UI.
    uint32_t m_dso = 0;

    // The effective DSO specifies overrides for all paging state relevant for
    // the current type, whether reflecting current hardware state or overridden
    // by the paging widget.
    uint32_t m_effective_dso = 0;

    // Current stale data bus byte. Updated once per update.
    uint8_t m_stale_data_bus_byte = 0;

    // Whether to treat memory-mapped I/O as readable for debug purposes when
    // configured, or always unreadable. (Not all memory-mapped I/O addresses
    // are debuggable; non-debuggable ones are always unreadable.)
    bool m_debug_read_mmio = true;

    std::shared_ptr<const BBCMicroReadOnlyState> m_beeb_state;
    std::shared_ptr<const BBCMicroDebugState> m_beeb_debug_state;

    virtual void DoImGui2() = 0;

    // Returns false with *value=0 if address unreadable.
    struct ReadByteResultBits {
        // Set if a value was read.
        bool got_value : 1;

        // Set if the location is writeable.
        bool can_write : 1;

        // Set if the location would be I/O when written.
        //
        // TODO: this flag is currently unused, but surely something could be
        // done?
        bool io_write : 1;

        //// Set if this is I/O that isn't currently set up to work with the
        //// debugger. Shown as '--'.
        //bool undebuggable_io : 1;
    };

    union ReadByteResult {
        uint8_t value = 0;
        ReadByteResultBits bits;
    };

    // result is combination of ReadByteResult flags.
    ReadByteResult ReadByte(uint8_t *value,
                            uint8_t *address_flags,
                            uint8_t *byte_flags,
                            uint16_t addr,
                            bool mos);

    void DoDebugPageOverrideImGui();

    // If mouse clicked 2 and last item (whatever it was...) hovered, pops up
    // a popup for that byte/address with at least the DoByteDebugGui stuff.
    //void DoAddressPopupGui(M6502Word addr,bool mos);
    void DoBytePopupGui(const DebugBigPage *dbp, M6502Word addr);

    // Address info, checkboxes for breakpoint flags, etc.
    void DoByteDebugGui(const DebugBigPage *dbp, M6502Word addr);

    RevealTargetUI *DoRevealByteGui();
    RevealTargetUI *DoRevealAddressGui();
    RevealTargetUI *DoRevealGui(const char *text, bool address);

    void ApplyOverridesForDebugBigPage(const DebugBigPage *dbp);

    const DebugBigPage *GetDebugBigPageForAddress(M6502Word addr,
                                                  bool mos);

    uint32_t GetDebugStateOverrideMask() const;

    // If required state implied by m_dso is unavailable, display a suitable
    // message.
    bool IsStateUnavailableImGui() const;

  private:
    DebugBigPage m_dbps[2][16]; //[mos][mem big page]
    uint32_t m_popup_id = 0;    //salt for byte popup gui IDs

    bool DoDebugByteFlagsGui(const char *str,
                             uint8_t *flags);
    void DoDebugByteFlagGui(bool *changed,
                            uint8_t *flags,
                            const char *prefix,
                            const char *suffix,
                            uint8_t mask);
    void DoDebugPageOverrideFlagImGui(uint32_t mask,
                                      uint32_t current,
                                      const char *name,
                                      const char *popup_name,
                                      uint32_t override_flag,
                                      uint32_t flag);
};

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

class RevealTargetUI {
  public:
    virtual void RevealAddress(M6502Word addr) = 0;
    virtual void RevealByte(const DebugUI::DebugBigPage *dbp, M6502Word addr) = 0;

  protected:
  private:
};

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

bool DebugUI::OnClose() {
    return false;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

void DebugUI::DoImGui() {
    for (size_t i = 0; i < 2; ++i) {
        for (size_t j = 0; j < 16; ++j) {
            m_dbps[i][j].valid = false;
        }
    }

    m_beeb_thread->DebugGetState(&m_beeb_state, &m_beeb_debug_state);

    {
        PagingState paging = m_beeb_state->paging;
        (*m_beeb_state->type->apply_dso_fn)(&paging, m_dso);
        m_effective_dso = (*m_beeb_state->type->get_dso_fn)(paging);
    }

    m_popup_id = 0;

    m_stale_data_bus_byte = m_beeb_state->DebugGetStaleDataBusByte();

    const BeebWindowSettings &settings = m_beeb_window->GetSettings();

    switch (settings.debugger_syntax) {
    case DebuggerSyntax_BBCBASIC:
        g_hex = "&";
        g_bin = "0b"; //there's no actual syntax for this, so I just made one up.
        break;

    case DebuggerSyntax_Assembler:
        g_hex = "$";
        g_bin = "%";
        break;

    case DebuggerSyntax_C:
        g_hex = "0x";
        g_bin = "0b";
        break;
    }

    // TODO: hedging my bets a bit here. Maybe this will eventually end up per
    // window?
    m_debug_read_mmio = settings.debugger_show_mmio;

    this->DoImGui2();
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

void DebugUI::SetBeebWindow(BeebWindow *beeb_window) {
    m_beeb_window = beeb_window;
    ASSERT(!m_beeb_thread);
    m_beeb_thread = m_beeb_window->GetBeebThread();
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

uint32_t DebugUI::GetDebugStateOverrides() const {
    return m_dso;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

void DebugUI::SetDebugStateOverrides(uint32_t dso) {
    m_dso = dso;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

DebugUI::ReadByteResult DebugUI::ReadByte(uint8_t *value,
                                          uint8_t *addr_flags,
                                          uint8_t *byte_flags,
                                          uint16_t addr_,
                                          bool mos) {
    M6502Word addr = {addr_};

    const DebugBigPage *dbp = this->GetDebugBigPageForAddress(addr, mos);

    if (addr_flags) {
        if (dbp->bp.address_debug_flags) {
            *addr_flags = dbp->bp.address_debug_flags[addr.p.o];
        } else {
            *addr_flags = 0;
        }
    }

    if (byte_flags) {
        if (dbp->bp.byte_debug_flags) {
            *byte_flags = dbp->bp.byte_debug_flags[addr.p.o];
        } else {
            *byte_flags = 0;
        }
    }

    ReadByteResult result;

    // Set up can_write/io_write flags. Early out if it's read/write I/O.
    if (!(dbp->host_io_flags & HostIOFlag_NoIO)) {
        if (addr.p.o >= IO_BEGIN_ADDRESS.p.o && addr.p.o < IO_END_ADDRESS.p.o) {
            result.bits.io_write = true;

            if (!(dbp->host_io_flags & HostIOFlag_TST)) {
                DebugReadMMIOResult debug_read_result = m_beeb_state->DebugReadMMIO(value, addr, dbp->host_io_flags);
                switch (debug_read_result) {
                case DebugReadMMIOResult_Unset:
                    break;

                case DebugReadMMIOResult_Unmapped:
                    if (m_debug_read_mmio) {
                        *value = m_stale_data_bus_byte;
                        result.bits.got_value = true;
                    }
                    break;

                case DebugReadMMIOResult_GotValue:
                    if (m_debug_read_mmio) {
                        result.bits.got_value = true;
                    }
                    break;
                }

                result.bits.can_write = false;
                result.bits.io_write = true;
                return result;
            }
        }
    }

    if (dbp->bp.r) {
        *value = dbp->bp.r[addr.p.o];

        result.bits.got_value = true;
        result.bits.can_write = dbp->bp.writeable;
    }

    return result;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

//uint16_t DebugUI::GetDebugPage(uint16_t addr_) {
//    M6502Word addr={addr_};
//
//    this->PrepareForRead(addr);
//
//    return m_pages[addr.b.h]->flat_page;
//}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

//BBCMicro::DebugState::ByteDebugFlags DebugUI::GetDebugFlags(uint16_t addr_) {
//    M6502Word addr={addr_};
//
//    this->PrepareForRead(addr);
//
//    return m_pages[addr.b.h]->debug[addr.b.l];
//}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

void DebugUI::DoDebugPageOverrideImGui() {
    static const char ROM_POPUP[] = "rom_popup";
    static const char REGION_POPUP[] = "region_popup";
    static const char SHADOW_POPUP[] = "shadow_popup";
    static const char ANDY_POPUP[] = "andy_popup";
    static const char HAZEL_POPUP[] = "hazel_popup";
    static const char OS_POPUP[] = "os_popup";
    static const char PARASITE_ROM_POPUP[] = "parasite_rom_popup";
    static const char IFJ_POPUP[] = "ifj_popup";
    static const char ITU_POPUP[] = "itu_popup";

    uint32_t dso_mask = this->GetDebugStateOverrideMask();
    uint32_t dso_current = BBCMicro::DebugGetCurrentStateOverride(m_beeb_state.get());

    //if (dso_mask & BBCMicroDebugStateOverride_Parasite) {
    //    ImGui::CheckboxFlags("Parasite", &m_dso, BBCMicroDebugStateOverride_Parasite);
    //    ImGui::SameLine();
    //}

    if (m_dso & BBCMicroDebugStateOverride_Parasite) {
        this->DoDebugPageOverrideFlagImGui(dso_mask,
                                           dso_current,
                                           "Parasite ROM",
                                           PARASITE_ROM_POPUP,
                                           BBCMicroDebugStateOverride_OverrideParasiteROM,
                                           BBCMicroDebugStateOverride_ParasiteROM);

    } else {
        // ROM.
        if (dso_mask & BBCMicroDebugStateOverride_OverrideROM) {
            if (ImGui::Button("ROM")) {
                ImGui::OpenPopup(ROM_POPUP);
            }

            ImGui::SameLine();

            if (m_dso & BBCMicroDebugStateOverride_OverrideROM) {
                ImGui::Text("%c!", GetROMBankCode(m_dso >> BBCMicroDebugStateOverride_ROMShift & BBCMicroDebugStateOverride_ROMMask));
            } else {
                ImGui::Text("%c", GetROMBankCode(dso_current >> BBCMicroDebugStateOverride_ROMShift & BBCMicroDebugStateOverride_ROMMask));
            }

            if (ImGui::BeginPopup(ROM_POPUP)) {
                if (ImGui::Button("Use current")) {
                    m_dso &= ~BBCMicroDebugStateOverride_OverrideROM;
                    m_dso &= ~(BBCMicroDebugStateOverride_ROMMask << BBCMicroDebugStateOverride_ROMShift);
                    ImGui::CloseCurrentPopup();
                }

                ImGui::Text("Force");

                for (uint32_t i = 0; i < 16; ++i) {
                    ImGui::SameLine();

                    char text[2] = {};
                    text[0] = GetROMBankCode(i);

                    if (ImGui::Button(text)) {
                        m_dso |= BBCMicroDebugStateOverride_OverrideROM;
                        m_dso = (m_dso & ~(BBCMicroDebugStateOverride_ROMMask << BBCMicroDebugStateOverride_ROMShift)) | i << BBCMicroDebugStateOverride_ROMShift;
                        ImGui::CloseCurrentPopup();
                    }
                }

                ImGui::EndPopup();
            }
        }

        // Mapper region
        if (dso_mask & BBCMicroDebugStateOverride_OverrideMapperRegion) {
            ImGui::SameLine();

            if (ImGui::Button("Region")) {
                ImGui::OpenPopup(REGION_POPUP);
            }

            ImGui::SameLine();

            if (m_dso & BBCMicroDebugStateOverride_OverrideMapperRegion) {
                ImGui::Text("%c!", GetMapperRegionCode((uint8_t)(m_dso >> BBCMicroDebugStateOverride_MapperRegionShift & BBCMicroDebugStateOverride_MapperRegionMask)));
            } else {
                ImGui::Text("%c", GetMapperRegionCode((uint8_t)(dso_current >> BBCMicroDebugStateOverride_MapperRegionShift & BBCMicroDebugStateOverride_MapperRegionMask)));
            }

            if (ImGui::BeginPopup(REGION_POPUP)) {
                if (ImGui::Button("Use current")) {
                    m_dso &= ~BBCMicroDebugStateOverride_OverrideMapperRegion;
                    m_dso &= ~(BBCMicroDebugStateOverride_MapperRegionMask << BBCMicroDebugStateOverride_MapperRegionShift);
                    ImGui::CloseCurrentPopup();
                }

                ImGui::Text("Force Region");
                for (uint32_t i = 0; i < NUM_MAPPER_REGIONS; ++i) {
                    ImGui::SameLine();

                    char text[2] = {};
                    text[0] = GetMapperRegionCode(i);

                    if (ImGui::Button(text)) {
                        m_dso |= BBCMicroDebugStateOverride_OverrideMapperRegion;
                        m_dso &= ~(BBCMicroDebugStateOverride_MapperRegionMask << BBCMicroDebugStateOverride_MapperRegionShift);
                        m_dso |= i << BBCMicroDebugStateOverride_MapperRegionShift;
                        ImGui::CloseCurrentPopup();
                    }
                }

                ImGui::EndPopup();
            }
        }

        this->DoDebugPageOverrideFlagImGui(dso_mask,
                                           dso_current,
                                           "Shadow",
                                           SHADOW_POPUP,
                                           BBCMicroDebugStateOverride_OverrideShadow,
                                           BBCMicroDebugStateOverride_Shadow);

        this->DoDebugPageOverrideFlagImGui(dso_mask,
                                           dso_current,
                                           "ANDY",
                                           ANDY_POPUP,
                                           BBCMicroDebugStateOverride_OverrideANDY,
                                           BBCMicroDebugStateOverride_ANDY);

        this->DoDebugPageOverrideFlagImGui(dso_mask,
                                           dso_current,
                                           "HAZEL",
                                           HAZEL_POPUP,
                                           BBCMicroDebugStateOverride_OverrideHAZEL,
                                           BBCMicroDebugStateOverride_HAZEL);

        this->DoDebugPageOverrideFlagImGui(dso_mask,
                                           dso_current,
                                           "OS",
                                           OS_POPUP,
                                           BBCMicroDebugStateOverride_OverrideOS,
                                           BBCMicroDebugStateOverride_OS);

        this->DoDebugPageOverrideFlagImGui(dso_mask,
                                           dso_current,
                                           "IFJ",
                                           IFJ_POPUP,
                                           BBCMicroDebugStateOverride_OverrideIFJ,
                                           BBCMicroDebugStateOverride_IFJ);

        this->DoDebugPageOverrideFlagImGui(dso_mask,
                                           dso_current,
                                           "ITU",
                                           ITU_POPUP,
                                           BBCMicroDebugStateOverride_OverrideITU,
                                           BBCMicroDebugStateOverride_ITU);
    }

    ImGui::SameLine();

    if (ImGui::Button("Reset")) {
        m_dso &= BBCMicroDebugStateOverride_Parasite;
    }
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

//void DebugUI::DoAddressPopupGui(M6502Word addr,bool mos) {
//    static const char CONTEXT_POPUP_NAME[]="debug_ui_addr_context";
//
//    ImGuiIDPusher pusher(addr.w);
//    ImGuiIDPusher pusher2((int)m_popup_id++);
//
//    // Check for opening popup here.
//    //
//    // Don't use ImGui::BeginPopupContextItem(), as that doesn't work properly
//    // for text items.
//    if(ImGui::IsMouseClicked(1)) {
//        if(ImGui::IsItemHovered()) {
//            ImGui::OpenPopup(CONTEXT_POPUP_NAME);
//        }
//    }
//
//    if(ImGui::BeginPopup(CONTEXT_POPUP_NAME)) {
//        const DebugBigPage *dbp=this->GetDebugBigPageForAddress(addr,mos);
//        this->DoByteDebugGui(dbp,addr);
//        ImGui::EndPopup();
//    }
//}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

void DebugUI::DoBytePopupGui(const DebugBigPage *dbp, M6502Word addr) {
    static const char CONTEXT_POPUP_NAME[] = "debug_ui_byte_context";

    ImGuiIDPusher pusher(addr.w);
    ImGuiIDPusher pusher2((int)m_popup_id++);

    // Check for opening popup here.
    //
    // Don't use ImGui::BeginPopupContextItem(), as that doesn't work properly
    // for text items.
    if (ImGui::IsMouseClicked(1)) {
        if (ImGui::IsItemHovered()) {
            ImGui::OpenPopup(CONTEXT_POPUP_NAME);
        }
    }

    if (ImGui::BeginPopup(CONTEXT_POPUP_NAME)) {
        this->DoByteDebugGui(dbp, addr);
        ImGui::EndPopup();
    }
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

void DebugUI::DoByteDebugGui(const DebugBigPage *dbp, M6502Word addr) {
    const char *cpu = dbp->bp.metadata->is_parasite ? "Parasite" : "Host";

    ImGuiStyleColourPusher pusher;
    pusher.PushDefault(ImGuiCol_Text);

    ImGui::Text("Address: %s%04x (%s)", g_hex, addr.w, cpu);

    if (!dbp) {
        ImGui::Separator();
        ImGui::Text("Byte: *unknown*");
    } else {
        if (dbp->bp.address_debug_flags) {
            char addr_str[50];
            snprintf(addr_str, sizeof addr_str, "%s%04x (%s)", g_hex, addr.w, cpu);

            uint8_t addr_flags = dbp->bp.address_debug_flags[addr.p.o];
            if (this->DoDebugByteFlagsGui(addr_str, &addr_flags)) {
                uint32_t dso = dbp->bp.metadata->is_parasite ? BBCMicroDebugStateOverride_Parasite : 0;
                m_beeb_thread->Send(std::make_shared<BeebThread::DebugSetAddressDebugFlags>(addr, dso, addr_flags));
            }

            if (RevealTargetUI *reveal_target_ui = this->DoRevealAddressGui()) {
                reveal_target_ui->RevealAddress(addr);
            }
        }

        ImGui::Separator();

        const char *address_suffix = GetMinimalAddressSuffixForOffset(dbp->bp.metadata, addr);
        char byte_str[20];
        snprintf(byte_str, sizeof byte_str, "%s%04x%c%s",
                 g_hex, addr.w, ADDRESS_SUFFIX_SEPARATOR, address_suffix);

        ImGui::Text("Byte: %s (%s)",
                    byte_str,
                    dbp->bp.metadata->description.c_str());

        if (const uint8_t *byte_flags_ = BBCMicro::DebugGetReadByteDebugFlags(&dbp->bp, addr.p.o)) {
            uint8_t byte_flags = *byte_flags_;
            if (this->DoDebugByteFlagsGui(byte_str, &byte_flags)) {
                m_beeb_thread->Send(std::make_shared<BeebThread::DebugSetByteDebugFlags>(dbp->bp.metadata->debug_flags_index,
                                                                                         (uint16_t)addr.p.o,
                                                                                         byte_flags));
            }
        }

        if (RevealTargetUI *reveal_target_ui = this->DoRevealByteGui()) {
            reveal_target_ui->RevealByte(dbp, addr);
        }

        ImGui::Separator();

        if (dbp->bp.r) {
            uint8_t value = dbp->bp.r[addr.p.o];
            ImGuiByteValue("Value", value);
        } else {
            ImGui::TextUnformatted("Value: --");
        }
    }
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

RevealTargetUI *DebugUI::DoRevealAddressGui() {
    RevealTargetUI *ui = this->DoRevealGui("Reveal address...", true);
    return ui;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

RevealTargetUI *DebugUI::DoRevealByteGui() {
    RevealTargetUI *ui = this->DoRevealGui("Reveal byte...", false);
    return ui;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

RevealTargetUI *DebugUI::DoRevealGui(const char *text, bool address) {
    static const char POPUP_NAME[] = "reveal_target_selector_popup";
    RevealTargetUI *result = nullptr;

    ImGuiIDPusher pusher(text);

    if (ImGui::Button(text)) {
        ImGui::OpenPopup(POPUP_NAME);
    }

    if (ImGui::BeginPopup(POPUP_NAME)) {
        struct UI {
            DebugUI *debug;
            RevealTargetUI *target;
        };
        UI uis[BeebWindowPopupType_MaxValue];
        size_t num_uis = 0;

        uint32_t this_dso = this->GetDebugStateOverrides();

        for (int i = 0; i < BeebWindowPopupType_MaxValue; ++i) {
            UI ui;
            ui.debug = dynamic_cast<DebugUI *>(m_beeb_window->GetPopupByType((BeebWindowPopupType)i));
            if (ui.debug) {
                ui.target = dynamic_cast<RevealTargetUI *>(ui.debug);
                if (ui.target) {
                    if (address) {
                        // all good - any window can show an address.
                    } else {
                        uint32_t other_dso = ui.debug->GetDebugStateOverrides();
                        if ((other_dso & BBCMicroDebugStateOverride_Parasite) != (this_dso & BBCMicroDebugStateOverride_Parasite)) {
                            // parasite flag doesn't match! the other window
                            // can't show this specific byte.
                            ui.target = nullptr;
                        }
                    }

                    if (ui.target) {
                        uis[num_uis++] = ui;
                    }
                }
            }
        }

        if (num_uis == 0) {
            ImGui::Text("No suitable windows active");
        } else {
            for (size_t i = 0; i < num_uis; ++i) {
                if (ImGui::Selectable(uis[i].debug->GetName().c_str())) {
                    result = uis[i].target;
                }
            }
        }

        ImGui::EndPopup();
    }

    return result;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

void DebugUI::ApplyOverridesForDebugBigPage(const DebugBigPage *dbp) {
    m_dso &= dbp->bp.metadata->dso_mask;
    m_dso |= dbp->bp.metadata->dso_value;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

bool DebugUI::DoDebugByteFlagsGui(const char *str,
                                  uint8_t *flags) {
    bool changed = false;

    this->DoDebugByteFlagGui(&changed, flags, "Break on read", str, BBCMicroByteDebugFlag_BreakRead);
    this->DoDebugByteFlagGui(&changed, flags, "Break on write", str, BBCMicroByteDebugFlag_BreakWrite);
    this->DoDebugByteFlagGui(&changed, flags, "Break on execute", str, BBCMicroByteDebugFlag_BreakExecute);

    return changed;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

void DebugUI::DoDebugByteFlagGui(bool *changed,
                                 uint8_t *flags,
                                 const char *prefix,
                                 const char *suffix,
                                 uint8_t mask) {
    bool flag = !!(*flags & mask);

    char label[1000]; //1000 = large enough
    snprintf(label, sizeof label, "%s %s", prefix, suffix);

    if (ImGui::Checkbox(label, &flag)) {
        if (flag) {
            *flags |= mask;
        } else {
            *flags &= ~mask;
        }

        *changed = true;
    }
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

const DebugUI::DebugBigPage *DebugUI::GetDebugBigPageForAddress(M6502Word addr,
                                                                bool mos) {
    ASSERT((int)mos == 0 || (int)mos == 1);

    DebugUI::DebugBigPage *dbp = &m_dbps[mos][addr.p.p];

    if (!dbp->valid) {
        BBCMicro::DebugGetBigPageForAddress(&dbp->bp, m_beeb_state.get(), m_beeb_debug_state.get(), addr, mos, m_dso);

        //if (dbp->bp.r) {
        //    memcpy(dbp->ram_buffer, dbp->bp.r, BIG_PAGE_SIZE_BYTES);
        //    dbp->bp.r = dbp->ram_buffer;
        //}

        //if (dbp->bp.byte_debug_flags) {
        //    ASSERT(dbp->bp.address_debug_flags);

        //    memcpy(dbp->byte_flags_buffer, dbp->bp.byte_debug_flags, BIG_PAGE_SIZE_BYTES);
        //    dbp->bp.byte_debug_flags = dbp->byte_flags_buffer;

        //    memcpy(dbp->addr_flags_buffer, dbp->bp.address_debug_flags, BIG_PAGE_SIZE_BYTES);
        //    dbp->bp.address_debug_flags = dbp->addr_flags_buffer;
        //} else {
        //    ASSERT(!dbp->bp.address_debug_flags);
        //}

        dbp->host_io_flags = dbp->bp.metadata->host_io_flags;

        dbp->valid = true;
    }

    return dbp;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

uint32_t DebugUI::GetDebugStateOverrideMask() const {
    uint32_t dso_mask = m_beeb_state->type->dso_mask;

    if (m_beeb_state->parasite_type != BBCMicroParasiteType_None) {
        dso_mask |= (BBCMicroDebugStateOverride_Parasite |
                     BBCMicroDebugStateOverride_ParasiteROM |
                     BBCMicroDebugStateOverride_OverrideParasiteROM);
    }

    return dso_mask;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

bool DebugUI::IsStateUnavailableImGui() const {
    if (m_dso & BBCMicroDebugStateOverride_Parasite) {
        if (!(this->GetDebugStateOverrideMask() & BBCMicroDebugStateOverride_Parasite)) {
            ImGui::TextUnformatted("State not available");
            return true;
        }
    }

    return false;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

// These want to be the same width, so the UI doesn't jiggle around if the
// values are changing rapidly.
static const char DSO_FLAG_ON[] = "on ";
static const char DSO_FLAG_OFF[] = "off";

void DebugUI::DoDebugPageOverrideFlagImGui(uint32_t mask,
                                           uint32_t current,
                                           const char *name,
                                           const char *popup_name,
                                           uint32_t override_mask,
                                           uint32_t flag_mask) {
    if (!(mask & override_mask)) {
        return;
    }

    ImGui::SameLine();

    if (ImGui::Button(name)) {
        ImGui::OpenPopup(popup_name);
    }

    ImGui::SameLine();

    if (m_dso & override_mask) {
        ImGui::Text("%s!", m_dso & flag_mask ? DSO_FLAG_ON : DSO_FLAG_OFF);
    } else {
        ImGui::Text("%s", current & flag_mask ? DSO_FLAG_ON : DSO_FLAG_OFF);
    }

    if (ImGui::BeginPopup(popup_name)) {
        if (ImGui::Button("Use current")) {
            m_dso &= ~override_mask;
            m_dso &= ~flag_mask;
            ImGui::CloseCurrentPopup();
        }

        if (ImGui::Button("Force on")) {
            m_dso |= override_mask;
            m_dso |= flag_mask;
            ImGui::CloseCurrentPopup();
        }

        if (ImGui::Button("Force off")) {
            m_dso |= override_mask;
            m_dso &= ~flag_mask;
            ImGui::CloseCurrentPopup();
        }

        ImGui::EndPopup();
    }
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

template <class DerivedType>
static std::unique_ptr<DerivedType> CreateDebugUI(BeebWindow *beeb_window, ImVec2 default_size = {}) {
    std::unique_ptr<DerivedType> ptr = std::make_unique<DerivedType>();

    ptr->SetBeebWindow(beeb_window);

    if (default_size.x != 0 && default_size.y != 0) {
        ptr->SetDefaultSize(default_size);
    } else {
        ASSERT(ptr->GetDefaultSize() != ImVec2(0.f, 0.f));
    }

    return ptr;
}

template <class DerivedType>
static std::unique_ptr<DerivedType> CreateParasiteDebugUI(BeebWindow *beeb_window, ImVec2 default_size = {}) {
    std::unique_ptr<DerivedType> ptr = CreateDebugUI<DerivedType>(beeb_window, default_size);

    uint32_t dso = ptr->GetDebugStateOverrides();
    dso |= BBCMicroDebugStateOverride_Parasite;
    ptr->SetDebugStateOverrides(dso);

    return ptr;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

class SystemDebugWindow : public DebugUI {
  public:
  protected:
    void DoImGui2() override {
        char cycles_str[MAX_UINT64_THOUSANDS_SIZE];

        GetThousandsString(cycles_str, m_beeb_state->cycle_count.n >> RSHIFT_CYCLE_COUNT_TO_2MHZ);
        ImGui::Text("2 MHz host cycles = %s", cycles_str);

        switch (m_beeb_state->parasite_type) {
        default:
            break;

        case BBCMicroParasiteType_External3MHz6502:
            GetThousandsString(cycles_str, Get3MHzCycleCount(m_beeb_state->cycle_count));
            ImGui::Text("3 MHz parasite cycles = %s", cycles_str);
            break;

        case BBCMicroParasiteType_MasterTurbo:
            GetThousandsString(cycles_str, m_beeb_state->cycle_count.n >> RSHIFT_CYCLE_COUNT_TO_4MHZ);
            ImGui::Text("4 MHz parasite cycles = %s", cycles_str);
            break;
        }

        ImGui::Text("Run time = %s", GetCycleCountString(m_beeb_state->cycle_count).c_str());

        if (m_beeb_debug_state && m_beeb_debug_state->halt_reason != BBCMicroHaltReason_None) {
            ImGui::Text("State = halted (%s)", GetBBCMicroHaltReasonEnumName(m_beeb_debug_state->halt_reason));
            if (m_beeb_debug_state->halt_addr >= 0) {
                ImGui::Text("Halt address = %s%04x", g_hex, m_beeb_debug_state->halt_addr);
            }
            if (m_beeb_debug_state->halt_cpu_metadata) {
                ImGui::Text("Halt CPU = %s", m_beeb_debug_state->halt_cpu_metadata->name);
            }
        } else {
            ImGui::TextUnformatted("State = running");
        }

        ImGuiHeader("Update Flags");
        {
            uint32_t flags = m_beeb_thread->GetUpdateFlags();
            auto update_rom_type = (BBCMicroUpdateROMType)(flags >> BBCMicroUpdateFlag_UpdateROMTypeShift & BBCMicroUpdateFlag_UpdateROMTypeMask);
            auto update_system_type = (BBCMicroUpdateSystemType)(flags >> BBCMicroUpdateFlag_UpdateSystemTypeShift & BBCMicroUpdateFlag_UpdateSystemTypeMask);
            flags &= ~((BBCMicroUpdateFlag_UpdateROMTypeMask << BBCMicroUpdateFlag_UpdateROMTypeShift) |
                       (BBCMicroUpdateFlag_UpdateSystemTypeMask << BBCMicroUpdateFlag_UpdateSystemTypeShift));
            for (uint32_t mask = 1; mask != 0; mask <<= 1) {
                if (flags & mask) {
                    const char *flag = GetBBCMicroUpdateFlagEnumName(mask);
                    ImGui::BulletText("%s", flag);
                }
            }
            ImGui::BulletText("ROM Type: %s", GetBBCMicroUpdateROMTypeEnumName(update_rom_type));
            ImGui::BulletText("System Type: %s", GetBBCMicroUpdateSystemTypeEnumName(update_system_type));
        }

        ImGuiHeader("Other Internal State");
        ImGui::Text("Breakpoint change counter = %" PRIu64, m_beeb_debug_state->GetBreakpointsChangedCounter()); // TODO: ok, so is it "change" or "changed"
        ImGui::Text("Num bytes+addresses with breakpoints = %" PRIu64, m_beeb_debug_state->num_breakpoint_bytes);
        ImGui::Text("Num host instruction callbacks = %zu", m_beeb_debug_state->num_host_instruction_callbacks);
        ImGui::Text("Num host write callbacks = %zu", m_beeb_debug_state->num_host_write_callbacks);
    }

  private:
};

std::unique_ptr<SettingsUI> CreateSystemDebugWindow(BeebWindow *beeb_window) {
    return CreateDebugUI<SystemDebugWindow>(beeb_window, ImVec2(350, 180));
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

class M6502DebugWindow : public DebugUI {
  public:
    M6502DebugWindow()
        : DebugUI(&g_6502_table) {
        this->SetDefaultSize(ImVec2(427, 258));
    }

  protected:
    void DoImGui2() override {
        if (this->IsStateUnavailableImGui()) {
            return;
        }

        //ImGui::Text("m_dso=0x%" PRIx32, m_dso);
        if (this->cst->WasActioned(g_reset_relative_cycles_command)) {
            m_beeb_thread->Send(std::make_shared<BeebThread::CallbackMessage>([dso = m_dso](BBCMicro *m) -> void {
                m->DebugResetRelativeCycleBase(dso);
            }));
        }

        uint64_t absolute_cycles = m_beeb_state->DebugGetCPUCycless(m_dso, m_beeb_state->cycle_count);
        uint64_t relative_cycles;
        bool reset_on_breakpoint;
        {
            BBCMicroDebugState::RelativeCycleCountBase BBCMicroDebugState::*base_mptr = BBCMicro::DebugGetRelativeCycleCountBaseMPtr(*m_beeb_state, m_dso);
            ASSERT(base_mptr);
            const BBCMicroDebugState::RelativeCycleCountBase *base = &((*m_beeb_debug_state).*base_mptr);
            reset_on_breakpoint = base->reset_on_breakpoint;

            CycleCount relative_base = base->recent;
            if (relative_base.n == m_beeb_state->cycle_count.n - 1) {
                // Recent is not interesting - the CPU literally just hit it.
                relative_base = base->prev;
            }

            relative_cycles = absolute_cycles - m_beeb_state->DebugGetCPUCycless(m_dso, relative_base);
        }

        this->cst->SetTicked(g_toggle_reset_relative_cycles_on_breakpoint_command, reset_on_breakpoint);
        if (this->cst->WasActioned(g_toggle_reset_relative_cycles_on_breakpoint_command)) {
            m_beeb_thread->Send(std::make_shared<BeebThread::CallbackMessage>([dso = m_dso](BBCMicro *m) -> void {
                m->DebugToggleResetRelativeCycleBaseOnBreakpoint(dso);
            }));
        }

        BBCMicroCPURunState cpu_run_state;
        bool resetting;
        m_beeb_state->DebugGetCPURunState(&cpu_run_state, &resetting);

        ImGui::Text("Run state: %s", GetBBCMicroCPURunStateEnumName(cpu_run_state));
        ImGui::Text("Resetting: %s", BOOL_STR(resetting));

        const M6502 *cpu = m_beeb_state->DebugGetM6502(m_dso);

        this->Reg("A", cpu->a);
        this->Reg("X", cpu->x);
        this->Reg("Y", cpu->y);
        ImGui::Text("PC = %s%04x", g_hex, cpu->opcode_pc.w);
        ImGui::Text("S = %s01%02x", g_hex, cpu->s.b.l);
        uint8_t opcode = M6502_GetOpcode(cpu);
        const char *mnemonic = cpu->config->instructions[opcode].mnemonic;
        const char *mode_name = M6502AddrMode_GetName(cpu->config->instructions[opcode].mode);

        M6502P p = M6502_GetP(cpu);
        char pstr[9];
        ImGui::Text("P = %s%02x %s", g_hex, p.value, M6502P_GetString(pstr, p));

        ImGui::Text("Opcode = %s%02x %03d - %s %s", g_hex, opcode, opcode, mnemonic, mode_name);
        ImGui::Text("tfn = %s", GetFnName(cpu->tfn));
        ImGui::Text("ifn = %s", GetFnName(cpu->ifn));
        ImGui::Text("Address = %s%04x; Data = %s%02x %03d %s%s %s", g_hex, cpu->abus.w, g_hex, cpu->dbus, cpu->dbus, g_bin, BINARY_BYTE_STRINGS[cpu->dbus], GetByteStringEscaped(cpu->dbus)->c_str());
        ImGui::Text("Access = %s", M6502ReadType_GetName(cpu->read));

        char cycles_str[MAX_UINT64_THOUSANDS_SIZE];

        GetThousandsString(cycles_str, absolute_cycles);
        ImGui::Text("Absolute cycles = %s", cycles_str);

        GetThousandsString(cycles_str, relative_cycles);
        ImGui::Text("Relative cycles = %s", cycles_str);

        ImGui::SameLine();
        this->cst->DoButton(g_reset_relative_cycles_command);
        ImGui::SameLine();
        this->cst->DoToggleCheckbox(g_toggle_reset_relative_cycles_on_breakpoint_command);
    }

  private:
    void Reg(const char *name, uint8_t value) {
        ImGui::Text("%s = %s%02x %03d %s%s", name, g_hex, value, value, g_bin, BINARY_BYTE_STRINGS[value]);
    }
};

std::unique_ptr<SettingsUI> CreateHost6502DebugWindow(BeebWindow *beeb_window) {
    return CreateDebugUI<M6502DebugWindow>(beeb_window);
}

std::unique_ptr<SettingsUI> CreateParasite6502DebugWindow(BeebWindow *beeb_window) {
    return CreateParasiteDebugUI<M6502DebugWindow>(beeb_window);
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

LOG_DEFINE(HEXEDIT, "HEXEDIT", &log_printer_stdout_and_debugger, true);

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(HexEditor::Options, headers, hex, ascii, grey_00s, upper_case, grey_nonprintables);

struct MemoryDebugWindowPersistentData {
    HexEditor::Options hex_editor_options;
    std::string save_begin;
    std::string save_end;
    bool specify_end = false;
    size_t num_columns = HexEditor::DEFAULT_NUM_COLUMNS;
    float scroll_y = -1.f;
};
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(MemoryDebugWindowPersistentData, hex_editor_options, save_begin, save_end, specify_end, num_columns, scroll_y);

class MemoryDebugWindow : public DebugUI,
                          public RevealTargetUI {
  public:
    MemoryDebugWindow()
        : m_handler(this)
        , m_hex_editor(&m_handler) {
        this->SetDefaultSize(ImVec2(600, 450));
        this->SetPersistentData(&m_persistent);
    }

    void AllowMOSToggle() {
        m_show_mos_toggle = true;
    }

    virtual void RevealAddress(M6502Word addr) override {
        m_hex_editor.SetOffset(addr.w);
    }

    virtual void RevealByte(const DebugUI::DebugBigPage *dbp, M6502Word addr) override {
        this->ApplyOverridesForDebugBigPage(dbp);
        this->RevealAddress(addr);
    }

    void LoadPersistentData(const nlohmann::json &j) override {
        this->DebugUI::LoadPersistentData(j);
        m_hex_editor.options = m_persistent.hex_editor_options;
        m_hex_editor.SetNumColumns(m_persistent.num_columns);
        if (m_persistent.scroll_y >= 0.f) {
            m_hex_editor.SetNextFrameScrollY(m_persistent.scroll_y);
        }
        strlcpy(m_handler.m_save_begin_buffer, m_persistent.save_begin.c_str(), sizeof m_handler.m_save_begin_buffer);
        strlcpy(m_handler.m_save_end_buffer, m_persistent.save_end.c_str(), sizeof m_handler.m_save_end_buffer);
    }

    nlohmann::json SavePersistentData() override {
        m_persistent.hex_editor_options = m_hex_editor.options;
        m_persistent.num_columns = m_hex_editor.GetNumColumns();
        m_persistent.scroll_y = m_hex_editor.GetLastFrameScrollY();
        m_persistent.save_begin = m_handler.m_save_begin_buffer;
        m_persistent.save_end = m_handler.m_save_end_buffer;
        return this->DebugUI::SavePersistentData();
    }

  protected:
    void DoImGui2() override {
        this->DoDebugPageOverrideImGui();

        if (m_show_mos_toggle) {
            if (HasIndependentMOSView(m_beeb_state->type->type_id)) {
                ImGui::SameLine();
                ImGui::Checkbox("MOS's view", &this->m_handler.mos);
            }
        }

        m_hex_editor.DoImGui();
    }

  private:
    class Handler : public HexEditorHandler {
      public:
        bool mos = false;

        explicit Handler(MemoryDebugWindow *window)
            : m_window(window) {
        }

        void ReadByte(HexEditorByte *byte, size_t offset) override {
            //M6502Word addr = {(uint16_t)offset};

            ReadByteResult result = m_window->ReadByte(&byte->value, nullptr, nullptr, (uint16_t)offset, false);

            byte->got_value = result.bits.got_value;
            byte->can_write = result.bits.can_write;

            //const DebugBigPage *dbp = m_window->GetDebugBigPageForAddress(addr, false);

            //if (!dbp || !dbp->bp.r) {
            //    byte->got_value = false;
            //} else {
            //    byte->got_value = true;
            //    byte->value = dbp->bp.r[addr.p.o];
            //    byte->can_write = dbp->bp.writeable;
            //}
        }

        void WriteByte(size_t offset, uint8_t value) override {
            std::vector<uint8_t> data;
            data.resize(1);
            data[0] = value;

            m_window->m_beeb_thread->Send(std::make_shared<BeebThread::DebugSetBytesMessage>((uint16_t)offset,
                                                                                             m_window->m_dso,
                                                                                             this->mos,
                                                                                             std::move(data)));
        }

        size_t GetSize() override {
            return 65536;
        }

        void DebugPrint(const char *fmt, ...) override {
            va_list v;

            va_start(v, fmt);
            LOGV(HEXEDIT, fmt, v);
            va_end(v);
        }

        void DoContextPopupExtraGui(bool hex, size_t offset) override {
            M6502Word addr = {(uint16_t)offset};
            const DebugBigPage *dbp = m_window->GetDebugBigPageForAddress(addr, false);
            m_window->DoByteDebugGui(dbp, addr);

            ImGui::Separator();
            this->HexEditorHandler::DoContextPopupExtraGui(hex, offset);
        }

        void DoOptionsPopupExtraGui() override {
            ImGui::Separator();

            ImGui::InputText("Save Begin", m_save_begin_buffer, sizeof m_save_begin_buffer);

            const char *label = m_window->m_persistent.specify_end ? "Save End" : "Save Size";
            ImGui::InputText(label, m_save_end_buffer, sizeof m_save_end_buffer);

            if (ImGui::Checkbox("Specify End", &m_window->m_persistent.specify_end)) {
                uint16_t begin;
                uint32_t end_or_size;
                if (this->GetSaveParameters(&begin, &end_or_size)) {
                    if (m_window->m_persistent.specify_end) {
                        // end_or_size was size
                        snprintf(m_save_end_buffer, sizeof m_save_end_buffer, "0x%x", begin + end_or_size);
                    } else {
                        // end_or_size was end
                        snprintf(m_save_end_buffer, sizeof m_save_end_buffer, "0x%x", end_or_size - begin);
                    }
                }
            }

            uint16_t begin;
            uint32_t end_or_size;
            bool save_enabled = this->GetSaveParameters(&begin, &end_or_size);
            if (save_enabled) {
                if (m_window->m_persistent.specify_end && end_or_size < begin) {
                    save_enabled = false;
                }
            }

            {
                ImGuiStyleColourPusher pusher;
                pusher.PushDisabledButtonColours(!save_enabled);
                if (ImGui::Button("Save memory...") && save_enabled) {
                    SaveFileDialog fd(SAVE_MEMORY_SELECTOR_GUID, m_window->m_beeb_window->GetAppHandler());

                    fd.AddAllFilesFilter();

                    std::string path;
                    if (fd.Open(m_window->m_beeb_window->GetSDLWindow(), &path)) {
                        uint32_t end;
                        if (m_window->m_persistent.specify_end) {
                            end = end_or_size;
                        } else {
                            end = begin + end_or_size;
                        }

                        // (this clamp means that addr has to be the full 32
                        // bits. But this value is the terminating value, so the
                        // cast to uint16_t inside the loop is quite safe.)
                        end = std::min(end, 0x10000u);

                        std::vector<uint8_t> buffer;
                        for (uint32_t addr = begin; addr != end; ++addr) {
                            uint8_t value;
                            m_window->ReadByte(&value, nullptr, nullptr, (uint16_t)addr, this->mos);
                            buffer.push_back(value);
                        }

                        Messages msgs(m_window->m_beeb_window->GetMessageList());
                        SaveFile(buffer, path, &msgs);
                    }
                }
            }
        }

        void GetAddressText(char *text,
                            size_t text_size,
                            size_t offset,
                            bool upper_case) override {
            const DebugBigPage *dbp = m_window->GetDebugBigPageForAddress({(uint16_t)offset}, this->mos);
            const char *address_suffix = GetAlignedAddressSuffixForOffset(dbp->bp.metadata, {(uint16_t)offset});

            snprintf(text,
                     text_size,
                     upper_case ? "%s%04X%c%s" : "%s%04x%c%s",
                     g_hex,
                     (unsigned)offset,
                     ADDRESS_SUFFIX_SEPARATOR,
                     address_suffix);
        }

        bool ParseAddressText(size_t *offset, const char *text) override {
            uint16_t addr;
            if (!ParseAddress(&addr,
                              &m_window->m_dso,
                              m_window->m_beeb_state->type,
                              text,
                              m_window->m_beeb_window->GetSymbolTable())) {
                return false;
            }

            *offset = addr;
            return true;
        }

        int GetNumAddressChars() override {
            // 012345678
            // xx`$xxxxx
            return 8;
        }

        const std::vector<std::string> *GetCharFromByteTranslationTable() override {
            return &g_byte_strings_bbc;
        }

        int GetByteForWchar(uint32_t ch) override {
            if (ch == 0xa3) {
                // Translate BRITISH POUND SIGN into 96.
                return 96;
            } else {
                // This will pass GRAVE ACCENT through as 96 too. But that's OK.
                // b2 does try to work ok with US layout keyboards.
                return this->HexEditorHandler::GetByteForWchar(ch);
            }
        }

      protected:
      private:
        char m_save_begin_buffer[50] = {};
        char m_save_end_buffer[50] = {};
        MemoryDebugWindow *const m_window;

        bool GetSaveParameters(uint16_t *begin, uint32_t *end_or_size) const {
            if (!GetUInt16FromString(begin, m_save_begin_buffer)) {
                return false;
            }

            if (!GetUInt32FromString(end_or_size, m_save_end_buffer)) {
                return false;
            }

            return true;
        }

        friend class MemoryDebugWindow;
    };

    bool m_show_mos_toggle = false;
    Handler m_handler;
    HexEditor m_hex_editor;
    MemoryDebugWindowPersistentData m_persistent;
};

std::unique_ptr<SettingsUI> CreateHostMemoryDebugWindow(BeebWindow *beeb_window) {
    std::unique_ptr<MemoryDebugWindow> window = CreateDebugUI<MemoryDebugWindow>(beeb_window);
    window->AllowMOSToggle();
    return window;
}

std::unique_ptr<SettingsUI> CreateParasiteMemoryDebugWindow(BeebWindow *beeb_window) {
    return CreateParasiteDebugUI<MemoryDebugWindow>(beeb_window);
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

class ExtMemoryDebugWindow : public DebugUI {
  public:
    ExtMemoryDebugWindow() {
        this->SetDefaultSize(ImVec2(600, 450));

        m_memory_editor.ReadFn = &MemoryEditorRead;
        m_memory_editor.WriteFn = &MemoryEditorWrite;
    }

  protected:
    void DoImGui2() override {
        bool enabled;
        uint8_t l, h;

        if (const ExtMem *s = m_beeb_state->DebugGetExtMem()) {
            enabled = true;
            l = s->GetAddressL();
            h = s->GetAddressH();
        } else {
            enabled = false;
            h = l = 0; //inhibit spurious unused variable warning.
        }

        if (enabled) {
            this->Reg("L", l);
            this->Reg("H", h);

            m_memory_editor.DrawContents((uint8_t *)this, 16777216, 0);
        } else {
            ImGui::Text("External memory disabled");
        }
    }

  private:
    MemoryEditor m_memory_editor;

    // This code dates from before the MemoryEditor had a user_data parameter,
    // so the data parameter is used for that purpose.
    static ImU8 MemoryEditorRead(const ImU8 *data, size_t off, void *user_data) {
        (void)user_data;
        auto self = (ExtMemoryDebugWindow *)data;

        ASSERT((uint32_t)off == off);

        const ExtMem *s = self->m_beeb_state->DebugGetExtMem();
        return ExtMem::ReadMemory(s, (uint32_t)off);
    }

    // See comment for MemoryEditorRead.
    static void MemoryEditorWrite(ImU8 *data, size_t off, uint8_t d, void *user_data) {
        (void)user_data;
        auto self = (ExtMemoryDebugWindow *)data;

        self->m_beeb_thread->Send(std::make_shared<BeebThread::DebugSetExtByteMessage>((uint32_t)off, d));
    }

    void Reg(const char *name, uint8_t value) {
        ImGui::Text("%s = %s%02x %03d %s%s", name, g_hex, value, value, g_bin, BINARY_BYTE_STRINGS[value]);
    }
};

std::unique_ptr<SettingsUI> CreateExtMemoryDebugWindow(BeebWindow *beeb_window) {
    return CreateDebugUI<ExtMemoryDebugWindow>(beeb_window);
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

struct DisassemblyDebugWindowPersistentData {
    bool track_pc = false;
    bool show_symbols = false;
    bool show_column_lines = false;
};
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(DisassemblyDebugWindowPersistentData, track_pc, show_symbols, show_column_lines);

class DisassemblyDebugWindow : public DebugUI,
                               public RevealTargetUI {
  public:
    DisassemblyDebugWindow()
        : DebugUI(&g_disassembly_table) {
        this->SetDefaultSize(ImVec2(450, 500));
        this->SetPersistentData(&m_persistent);
    }

    uint32_t GetExtraImGuiWindowFlags() const override {
        // The bottom line of the disassembly should just be clipped
        // if it runs off the bottom... only drawing whole lines just
        // looks weird. But when that happens, dear imgui
        // automatically adds a scroll bar. And that's even weirder.
        return ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse;
    }

    void RevealAddress(M6502Word addr) override {
        m_persistent.track_pc = false;
        m_addr = addr.w;
    }

    void RevealByte(const DebugUI::DebugBigPage *dbp, M6502Word addr) override {
        this->ApplyOverridesForDebugBigPage(dbp);
        this->RevealAddress(addr);
    }

    void SetTrackPC(bool track_pc) {
        m_persistent.track_pc = track_pc;
    }

  protected:
    void DoImGui2() override {
        if (this->IsStateUnavailableImGui()) {
            return;
        }

        const M6502 *cpu = m_beeb_state->DebugGetM6502(m_dso);

        //const M6502Config *config;
        //uint16_t pc;
        //uint8_t a, x, y;
        //M6502Word sp;
        //M6502P p;
        uint8_t pc_is_mos[16];
        BBCMicro::DebugGetMemBigPageIsMOSTable(pc_is_mos, m_beeb_state.get(), m_dso);

        //const BBCMicroType *type;
        //bool halted;
        //{
        //    std::unique_lock<Mutex> lock;
        //    const BBCMicro *m = m_beeb_thread->LockBeeb(&lock);

        //    const M6502 *s = m->DebugGetM6502(m_dso);

        //    type = m->GetType();
        //    halted = m->DebugIsHalted();

        //    config = s->config;
        //    pc = s->opcode_pc.w;
        //    a = s->a;
        //    x = s->x;
        //    y = s->y;
        //    p = M6502_GetP(s);
        //    sp = s->s;
        //    m->DebugGetMemBigPageIsMOSTable(pc_is_mos, m_dso);
        //}

        this->cst->SetTicked(g_toggle_track_pc_command, m_persistent.track_pc);
        if (this->cst->WasActioned(g_toggle_track_pc_command)) {
            m_persistent.track_pc = !m_persistent.track_pc;

            if (m_persistent.track_pc) {
                // force snap to current PC if it's halted.
                m_old_pc = -1;
            }
        }

        this->cst->SetTicked(g_toggle_show_labels_command, m_persistent.show_symbols);
        if (this->cst->WasActioned(g_toggle_show_labels_command)) {
            m_persistent.show_symbols = !m_persistent.show_symbols;
        }

        this->cst->SetEnabled(g_back_command, !m_history.empty());
        if (this->cst->WasActioned(g_back_command)) {
            ASSERT(!m_history.empty());
            m_persistent.track_pc = false;
            m_addr = m_history.back();
            m_history.pop_back();
        }

        this->cst->SetEnabled(g_up_command, !m_persistent.track_pc);
        if (this->cst->WasActioned(g_up_command)) {
            this->Up(cpu->config, 1);
        }

        this->cst->SetEnabled(g_down_command, !m_persistent.track_pc);
        if (this->cst->WasActioned(g_down_command)) {
            this->Down(cpu->config, 1);
        }

        this->cst->SetEnabled(g_page_up_command, !m_persistent.track_pc);
        if (this->cst->WasActioned(g_page_up_command)) {
            this->Up(cpu->config, m_num_lines - 2);
        }

        this->cst->SetEnabled(g_page_down_command, !m_persistent.track_pc);
        if (this->cst->WasActioned(g_page_down_command)) {
            this->Down(cpu->config, m_num_lines - 2);
        }

        this->cst->SetEnabled(g_step_over_command, m_beeb_window->DebugIsRunEnabled());
        if (this->cst->WasActioned(g_step_over_command)) {
            m_beeb_window->DebugStepOver(m_dso);
        }

        this->cst->SetEnabled(g_step_in_command, m_beeb_window->DebugIsRunEnabled());
        if (this->cst->WasActioned(g_step_in_command)) {
            m_beeb_window->DebugStepIn(m_dso);
        }

        float maxY = ImGui::GetCurrentWindow()->Size.y; //-ImGui::GetTextLineHeight()-GImGui->Style.WindowPadding.y*2.f;

        this->DoDebugPageOverrideImGui();

        this->ByteRegUI("A", cpu->a);
        ImGui::SameLine();
        this->ByteRegUI("X", cpu->x);
        ImGui::SameLine();
        this->ByteRegUI("Y", cpu->y);
        ImGui::SameLine();
        const M6502P p = M6502_GetP(cpu);
        {
            char pstr[9];
            M6502P_GetString(pstr, p);
            ImGui::TextUnformatted("P=");
            ImGui::SameLine(0, 0);
            ImGui::TextUnformatted(pstr);
            if (ImGui::IsItemHovered()) {
                ImGui::BeginTooltip();
                this->ByteRegPopupContentsUI(p.value);
                ImGui::EndTooltip();
            }
            ImGui::SameLine();
        }
        this->ByteRegUI("S", cpu->s.b.l);
        ImGui::SameLine();
        this->WordRegUI("PC", cpu->opcode_pc);
        ImGui::SameLine();
        this->cst->DoToggleCheckbox(g_toggle_track_pc_command);

        this->cst->DoButton(g_back_command);

        if (ImGui::InputText("Address",
                             m_address_text, sizeof m_address_text,
                             ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_AutoSelectAll)) {
            uint16_t addr;
            if (ParseAddress(&addr, &m_dso, m_beeb_state->type, m_address_text, m_beeb_window->GetSymbolTable())) {
                this->GoTo(addr);
            } else {
                // Check if this looked like a symbol name that failed to resolve
                if (m_address_text[0] != '\0' && (isalpha(m_address_text[0]) || m_address_text[0] == '_')) {
                    // Store error message to display it in the UI
                    snprintf(m_symbol_error_text, sizeof(m_symbol_error_text),
                             "Symbol not found: %s", m_address_text);
                    m_symbol_error_time = ImGui::GetTime();
                }
                // For numeric parsing failures, we don't show an error since the input field
                // will just stay as-is, which is the expected behavior
            }
        }

        // Show symbol error message if recent
        if (m_symbol_error_text[0] != '\0') {
            double elapsed = ImGui::GetTime() - m_symbol_error_time;
            if (elapsed < 3.0) {                                                      // Show error for 3 seconds
                ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.3f, 0.3f, 1.0f)); // Red text
                ImGui::Text("%s", m_symbol_error_text);
                ImGui::PopStyleColor();
            } else {
                m_symbol_error_text[0] = '\0'; // Clear the error message
            }
        }

        this->cst->DoButton(g_step_over_command);
        ImGui::SameLine();
        this->cst->DoButton(g_step_in_command);
        ImGui::SameLine();
        this->cst->DoToggleCheckbox(g_toggle_show_labels_command);
        ImGui::SameLine();
        ImGui::Checkbox("Show column lines", &m_persistent.show_column_lines);

        if (m_persistent.track_pc) {
            if (m_beeb_debug_state && m_beeb_debug_state->halt_reason != BBCMicroHaltReason_None) {
                if (m_old_pc != cpu->opcode_pc.w) {
                    // well, *something* happened since last time...
                    m_addr = cpu->opcode_pc.w;
                    m_old_pc = cpu->opcode_pc.w;
                }
            } else {
                m_addr = cpu->opcode_pc.w;
            }
        }

        m_next_address_id = 0;
        m_num_lines = 0;
        uint16_t addr = m_addr;
        std::string ascii;

        // Set up table for disassembly
        int num_columns = m_persistent.show_symbols ? 5 : 4;
        ImGuiTableFlags table_flags = ImGuiTableFlags_Resizable;

        // Hide column lines by default, show only when hovering to resize
        // Unless user explicitly wants to see them all the time
        if (!m_persistent.show_column_lines) {
            table_flags |= ImGuiTableFlags_NoBordersInBodyUntilResize;
        }

        if (ImGui::BeginTable("disassembly_table", num_columns, table_flags)) {
            // Set up columns
            ImGui::TableSetupColumn("Address", ImGuiTableColumnFlags_WidthFixed, 80.0f);
            if (m_persistent.show_symbols) {
                ImGui::TableSetupColumn("Symbol", ImGuiTableColumnFlags_WidthStretch, 120.0f);
            }
            ImGui::TableSetupColumn("Bytes", ImGuiTableColumnFlags_WidthFixed, 80.0f);
            ImGui::TableSetupColumn("ASCII", ImGuiTableColumnFlags_WidthFixed, 60.0f);
            ImGui::TableSetupColumn("Instruction", ImGuiTableColumnFlags_WidthStretch, 150.0f);

            while (ImGui::GetCursorPosY() <= maxY) {
                ++m_num_lines;
                M6502Word line_addr = {addr};
                bool mos = !!pc_is_mos[line_addr.p.p];

                ImGuiIDPusher id_pusher(addr);

                uint8_t opcode_addr_flags;
                uint8_t opcode_byte_flags;
                uint8_t opcode;
                ReadByteResult opcode_read_result = this->ReadByte(&opcode, &opcode_addr_flags,
                                                                   &opcode_byte_flags,
                                                                   addr++,
                                                                   false);

                ascii.clear();

                const M6502Instruction *instr;
                if (opcode_read_result.bits.got_value) {
                    instr = &cpu->config->instructions[opcode];
                } else {
                    instr = &M6502_invalid_instruction;
                }

                M6502Word operand = {};
                M6502Word operand_addr_flags = {};
                M6502Word operand_byte_flags = {};
                ReadByteResult operand_l_read_result, operand_h_read_result;
                if (instr->num_bytes >= 2) {
                    operand_l_read_result = this->ReadByte(&operand.b.l,
                                                           &operand_addr_flags.b.l,
                                                           &operand_byte_flags.b.l,
                                                           addr++,
                                                           false);
                }
                if (instr->num_bytes >= 3) {
                    operand_h_read_result = this->ReadByte(&operand.b.h,
                                                           &operand_addr_flags.b.h,
                                                           &operand_byte_flags.b.h,
                                                           addr++,
                                                           false);
                }

                ImGuiStyleColourPusher pusher;
                if (line_addr.w == cpu->opcode_pc.w) {
                    pusher.Push(ImGuiCol_Text, ImVec4(1.f, 1.f, 0.f, 1.f));
                }

                const DebugBigPage *line_dbp = this->GetDebugBigPageForAddress(line_addr, false);

                ImGui::TableNextRow();

                // Column 0: Address
                ImGui::TableSetColumnIndex(0);
                const char *address_suffix = GetAlignedAddressSuffixForOffset(line_dbp->bp.metadata, line_addr);
                ImGui::Text("%s%04x%c%s", g_hex, line_addr.w, ADDRESS_SUFFIX_SEPARATOR, address_suffix);
                this->DoBytePopupGui(line_dbp, line_addr);

                // Column 1: Symbol (if enabled)
                int col_offset = 0;
                if (m_persistent.show_symbols) {
                    ImGui::TableSetColumnIndex(1);
                    const SymbolTable *symbol_table = m_beeb_window->GetSymbolTable();
                    const std::string *symbol_name = symbol_table->GetSymbolNameForAddress(line_addr.w, m_effective_dso, m_beeb_state->type);

                    if (symbol_name) {
                        ImGui::TextUnformatted(symbol_name->c_str());

                        // Add tooltip with detailed symbol information
                        // Only calculate details when actually hovering to avoid performance impact
                        if (ImGui::IsItemHovered()) {
                            SymbolDetails details = symbol_table->GetSymbolDetailsForAddress(line_addr.w, m_effective_dso, m_beeb_state->type);

                            ImGui::BeginTooltip();

                            // Show address prominently at the top
                            ImGui::Text("%s%04x%c%s", g_hex, line_addr.w, ADDRESS_SUFFIX_SEPARATOR, address_suffix);
                            ImGui::Separator();

                            if (details.symbols.empty()) {
                                ImGui::Text("%s", symbol_name->c_str());
                                ImGui::Text("(No additional details available)");
                            } else {
                                // Show each symbol on one line: name (contexts) [file]
                                for (size_t i = 0; i < details.symbols.size(); ++i) {
                                    const SymbolDetails::SymbolInFile &sif = details.symbols[i];

                                    // Build contexts string
                                    std::string contexts;
                                    if (sif.address_suffixes.empty()) {
                                        contexts = "All active";
                                    } else {
                                        for (size_t j = 0; j < sif.address_suffixes.size(); ++j) {
                                            if (j > 0) {
                                                contexts += ", ";
                                            }
                                            contexts += sif.address_suffixes[j];
                                        }
                                    }

                                    // Get just the filename
                                    std::string filename;
                                    if (!sif.file_path.empty()) {
                                        filename = sif.file_path;
                                        size_t slash_pos = filename.find_last_of("/\\");
                                        if (slash_pos != std::string::npos) {
                                            filename = filename.substr(slash_pos + 1);
                                        }
                                    }

                                    // Display: symbol (contexts) [file]
                                    if (!filename.empty()) {
                                        ImGui::Text("%s (%s) [%s]", sif.symbol_name.c_str(), contexts.c_str(), filename.c_str());
                                    } else {
                                        ImGui::Text("%s (%s)", sif.symbol_name.c_str(), contexts.c_str());
                                    }

                                    // Show full path on hover over this line
                                    if (!sif.file_path.empty() && ImGui::IsItemHovered()) {
                                        ImGui::SetTooltip("%s", sif.file_path.c_str());
                                    }
                                }
                            }

                            ImGui::EndTooltip();
                        }
                    }
                    col_offset = 1;
                }

                // Column: Bytes
                ImGui::TableSetColumnIndex(1 + col_offset);

                // Build hex bytes string
                std::string hex_bytes;
                this->ByteWithBreakpointBackground(opcode_addr_flags, opcode_byte_flags, opcode, opcode_read_result);
                this->DoBytePopupGui(line_dbp, line_addr);
                ascii += *GetByteStringBBC(opcode, &STRING_1_SPACE);

                if (instr->num_bytes >= 2) {
                    ImGui::SameLine(0, 2);
                    this->ByteWithBreakpointBackground(operand_addr_flags.b.l, operand_byte_flags.b.l, operand.b.l, operand_l_read_result);

                    M6502Word operand_l_addr = {(uint16_t)(line_addr.w + 1u)};
                    const DebugBigPage *operand_l_dbp = this->GetDebugBigPageForAddress(operand_l_addr, false);
                    this->DoBytePopupGui(operand_l_dbp, operand_l_addr);
                    ascii += *GetByteStringBBC(operand.b.l, &STRING_1_SPACE);
                }

                if (instr->num_bytes >= 3) {
                    ImGui::SameLine(0, 2);
                    this->ByteWithBreakpointBackground(operand_addr_flags.b.h, operand_byte_flags.b.h, operand.b.h, operand_h_read_result);

                    M6502Word operand_h_addr = {(uint16_t)(line_addr.w + 2u)};
                    const DebugBigPage *operand_h_dbp = this->GetDebugBigPageForAddress(operand_h_addr, false);
                    this->DoBytePopupGui(operand_h_dbp, operand_h_addr);
                    ascii += *GetByteStringBBC(operand.b.h, &STRING_1_SPACE);
                }

                // Column: ASCII
                ImGui::TableSetColumnIndex(2 + col_offset);
                ImGui::TextUnformatted(ascii.c_str());

                // Column: Instruction
                ImGui::TableSetColumnIndex(3 + col_offset);
                ImGui::Text("%s ", instr->mnemonic);

                switch (instr->mode) {
                default:
                    ASSERT(0);
                    [[fallthrough]];
                case M6502AddrMode_IMP:
                    break;

                case M6502AddrMode_REL:
                    {
                        M6502Word dest;
                        dest.w = addr + (uint16_t)(int16_t)(int8_t)operand.b.l;
                        this->AddWord("", dest.w, false, "");
                        this->AddBranchTakenIndicator(IsBranchTaken((M6502Condition)instr->branch_condition, p));
                    }
                    break;

                case M6502AddrMode_IMM:
                    {
                        char label[100];
                        snprintf(label, sizeof label, "%s%02x", g_hex, operand.b.l);

                        M6502Word imm_addr = {operand.b.l};
                        const DebugBigPage *imm_dbp = this->GetDebugBigPageForAddress(imm_addr, false);
                        this->DoClickableAddress("#", label, "", imm_dbp, imm_addr);
                    }
                    break;

                case M6502AddrMode_ZPG:
                    this->AddByte("", operand.b.l, false, "");
                    break;

                case M6502AddrMode_ZPX:
                    this->AddByte("", operand.b.l, false, ",X");
                    this->AddByte(IND_PREFIX, operand.b.l + cpu->x, mos, "");
                    break;

                case M6502AddrMode_ZPY:
                    this->AddByte("", operand.b.l, false, ",Y");
                    this->AddByte(IND_PREFIX, operand.b.l + cpu->y, mos, "");
                    break;

                case M6502AddrMode_ABS:
                    // TODO the MOS flag shouldn't apply to JSR or JMP.
                    this->AddWord("", operand.w, mos, "");
                    break;

                case M6502AddrMode_ABX:
                    this->AddWord("", operand.w, mos, ",X");
                    this->AddWord(IND_PREFIX, operand.w + cpu->x, mos, "");
                    break;

                case M6502AddrMode_ABY:
                    this->AddWord("", operand.w, mos, ",Y");
                    this->AddWord(IND_PREFIX, operand.w + cpu->y, mos, "");
                    break;

                case M6502AddrMode_INX:
                    this->AddByte("(", operand.b.l, false, ",X)");
                    this->DoIndirect((operand.b.l + cpu->x) & 0xff, mos, 0xff, 0);
                    break;

                case M6502AddrMode_INY:
                    this->AddByte("(", operand.b.l, false, "),Y");
                    this->DoIndirect(operand.b.l, mos, 0xff, cpu->y);
                    break;

                case M6502AddrMode_IND:
                    this->AddWord("(", operand.w, false, ")");
                    // doesn't handle the 6502 page crossing bug...
                    this->DoIndirect(operand.w, mos, 0xffff, 0);
                    break;

                case M6502AddrMode_ACC:
                    ImGui::SameLine(0.f, 0.f);
                    ImGui::TextUnformatted("A");
                    break;

                case M6502AddrMode_INZ:
                    this->AddByte("(", operand.b.l, false, ")");
                    this->DoIndirect(operand.b.l, mos, 0xff, 0);
                    break;

                case M6502AddrMode_INDX:
                    this->AddWord("(", operand.w, false, ",X)");
                    this->DoIndirect(operand.w + cpu->x, mos, 0xffff, 0);
                    break;

                case M6502AddrMode_ZPG_REL_ROCKWELL:
                    {
                        M6502Word dest;
                        dest.w = addr + (uint16_t)(int16_t)(int8_t)operand.b.h;
                        this->AddByte("", operand.b.l, false, "");
                        this->AddWord(",", dest.w, false, "");

                        uint8_t value;
                        if (this->ReadByte(&value, nullptr, nullptr, operand.b.l, false).bits.got_value) {
                            uint8_t bit;
                            bool set;
                            if (instr->branch_condition >= M6502Condition_BR0 && instr->branch_condition <= M6502Condition_BR7) {
                                bit = (uint8_t)(instr->branch_condition - M6502Condition_BR0);
                                set = false;
                            } else {
                                ASSERT(instr->branch_condition >= M6502Condition_BS0 && instr->branch_condition <= M6502Condition_BS7);
                                bit = (uint8_t)(instr->branch_condition - M6502Condition_BS0);
                                set = true;
                            }

                            this->AddBranchTakenIndicator(!!(value & 1 << bit) == set);
                        }
                    }
                    break;
                }
            }

            ImGui::EndTable();
        }

        if (ImGui::IsWindowHovered()) {
            ImGuiIO &io = ImGui::GetIO();

            m_wheel += io.MouseWheel;

            int wheel = (int)m_wheel;

            m_wheel -= (float)wheel;

            wheel *= 5; //wild guess...

            if (wheel < 0) {
                this->Down(cpu->config, -wheel);
            } else if (wheel > 0) {
                this->Up(cpu->config, wheel);
            }
        }
    }

  private:
    static const char IND_PREFIX[];

    uint16_t m_addr = 0;
    int32_t m_old_pc = -1;

    char m_address_text[100] = {};
    char m_symbol_error_text[200] = {};
    double m_symbol_error_time = 0.0;

    //std::vector<uint16_t> m_line_addrs;
    std::vector<uint16_t> m_history;
    int m_num_lines = 0;
    uint32_t m_next_address_id = 0;
    //char m_disassembly_text[100];
    float m_wheel = 0;
    DisassemblyDebugWindowPersistentData m_persistent;

    static bool IsBranchTaken(M6502Condition condition, M6502P p) {
        switch (condition) {
        case M6502Condition_Always:
            return true;

        case M6502Condition_CC:
            return !p.bits.c;

        case M6502Condition_CS:
            return !!p.bits.c;

        case M6502Condition_VC:
            return !p.bits.v;

        case M6502Condition_VS:
            return !!p.bits.v;

        case M6502Condition_NE:
            return !p.bits.z;

        case M6502Condition_EQ:
            return !!p.bits.z;

        case M6502Condition_PL:
            return !p.bits.n;

        case M6502Condition_MI:
            return !!p.bits.n;

        default:
            ASSERT(false);
            return false;
        }
    }

    static void AddBranchTakenIndicator(bool taken) {
        if (taken) {
            ImGui::SameLine(0.f, 0.f);
            ImGui::TextUnformatted(" (taken)");
        }
    }

    void ByteWithBreakpointBackground(uint8_t addr_flags,
                                      uint8_t byte_flags,
                                      uint8_t value,
                                      ReadByteResult result) {
        char text[3];
        if (result.bits.got_value) {
            text[0] = HEX_CHARS_LC[value >> 4];
            text[1] = HEX_CHARS_LC[value & 0xf];
        } else {
            text[0] = '-';
            text[1] = '-';
        }
        text[2] = 0;

        if ((addr_flags | byte_flags) & (BBCMicroByteDebugFlag_BreakExecute |
                                         BBCMicroByteDebugFlag_BreakRead |
                                         BBCMicroByteDebugFlag_BreakWrite)) {
            ImVec2 pos = ImGui::GetCursorScreenPos();
            ImVec2 size = ImGui::CalcTextSize(text);

            ImDrawList *draw_list = ImGui::GetWindowDrawList();

            draw_list->AddRectFilled(pos, pos + size, IM_COL32(128, 0, 0, 255));
        }

        ImGui::TextUnformatted(text);
    }

    void DoIndirect(uint16_t address, bool mos, uint16_t mask, uint16_t post_index) {
        M6502Word addr;

        this->ReadByte(&addr.b.l, nullptr, nullptr, address, mos);

        ++address;
        address &= mask;

        this->ReadByte(&addr.b.h, nullptr, nullptr, address, mos);

        addr.w += post_index;

        this->AddWord(IND_PREFIX, addr.w, mos, "");
    }

    void AddAddress(const char *prefix, uint16_t addr, bool mos, const char *suffix, const char *hex_format) {
        const DebugBigPage *dbp = this->GetDebugBigPageForAddress({addr}, mos);

        const char *address_suffix = GetMinimalAddressSuffixForOffset(dbp->bp.metadata, {addr});

        char label[100];

        // Check if we should use symbols instead of hex addresses
        if (m_persistent.show_symbols) {
            const SymbolTable *symbol_table = m_beeb_window->GetSymbolTable();

            // Use context-aware symbol lookup
            const std::string *symbol_name = symbol_table->GetSymbolNameForAddress(addr, m_effective_dso, m_beeb_state->type);

            if (symbol_name) {
                // Use symbol name instead of hex address
                snprintf(label, sizeof label, "%s%c%s", symbol_name->c_str(), ADDRESS_SUFFIX_SEPARATOR, address_suffix);
            } else {
                // No symbol found, use hex as fallback
                snprintf(label, sizeof label, hex_format, g_hex, addr, ADDRESS_SUFFIX_SEPARATOR, address_suffix);
            }
        } else {
            // Labels disabled, use hex address
            snprintf(label, sizeof label, hex_format, g_hex, addr, ADDRESS_SUFFIX_SEPARATOR, address_suffix);
        }

        this->DoClickableAddress(prefix, label, suffix, dbp, {addr});
    }

    void AddWord(const char *prefix, uint16_t w, bool mos, const char *suffix) {
        this->AddAddress(prefix, w, mos, suffix, "%s%04x%c%s");

        //static_assert(sizeof dbp->bp.metadata->codes == 3);
        //char label[] = {
        //    dbp->bp.metadata->codes[0],
        //    dbp->bp.metadata->codes[1],
        //    ADDRESS_PREFIX_SEPARATOR,
        //    '$',
        //    HEX_CHARS_LC[w >> 12 & 15],
        //    HEX_CHARS_LC[w >> 8 & 15],
        //    HEX_CHARS_LC[w >> 4 & 15],
        //    HEX_CHARS_LC[w & 15],
        //    0,
        //};
    }

    void AddByte(const char *prefix, uint8_t value, bool mos, const char *suffix) {
        this->AddAddress(prefix, value, mos, suffix, "%s%02x%c%s");

        //static_assert(sizeof dbp->bp.metadata->codes == 3);
        //char label[] = {
        //    dbp->bp.metadata->codes[0],
        //    dbp->bp.metadata->codes[1],
        //    ADDRESS_PREFIX_SEPARATOR,
        //    '$',
        //    HEX_CHARS_LC[value >> 4 & 15],
        //    HEX_CHARS_LC[value & 15],
        //    0,
        //};
    }

    void DoClickableAddress(const char *prefix,
                            const char *label,
                            const char *suffix,
                            const DebugBigPage *dbp,
                            M6502Word addr) {
        if (prefix[0] != 0) {
            ImGui::SameLine(0.f, 0.f);
            ImGui::TextUnformatted(prefix);
        }

        ImGui::SameLine(0.f, 0.f);

        {
            // No point using SmallButton - it doesn't set the
            // horizontal frame padding to 0.

            ImGuiIDPusher id_pusher(m_next_address_id++);

            ImGuiStyleVarPusher style_pusher(ImGuiStyleVar_FramePadding, ImVec2(0.f, 0.f));

            if (ImGui::ButtonEx(label, ImVec2(0.f, 0.f), ImGuiButtonFlags_AlignTextBaseLine)) {
                this->GoTo(addr.w); //TODO...
            }
        }

        this->DoBytePopupGui(dbp, addr);

        if (suffix[0] != 0) {
            ImGui::SameLine(0.f, 0.f);
            ImGui::TextUnformatted(suffix);
        }
    }

    void GoTo(uint16_t address) {
        if (m_history.empty() || m_addr != m_history.back()) {
            m_history.push_back(m_addr);
        }
        m_persistent.track_pc = false;
        m_addr = address;
    }

    void Up(const M6502Config *config, int n) {
        for (int i = 0; i < n; ++i) {
            uint8_t opcode;
            if (!this->ReadByte(&opcode, nullptr, nullptr, m_addr - 1, false).bits.got_value) {
                --m_addr;
                continue;
            }

            if (config->instructions[opcode].num_bytes == 1) {
                --m_addr;
                continue;
            }

            if (!this->ReadByte(&opcode, nullptr, nullptr, m_addr - 2, false).bits.got_value) {
                --m_addr;
                continue;
            }

            if (config->instructions[opcode].num_bytes == 2) {
                m_addr -= 2;
                continue;
            }

            m_addr -= 3;
        }
    }

    void Down(const M6502Config *config, int n) {
        for (int i = 0; i < n; ++i) {
            uint8_t opcode;
            if (!this->ReadByte(&opcode, nullptr, nullptr, m_addr, false).bits.got_value) {
                ++m_addr;
            } else {
                m_addr += config->instructions[opcode].num_bytes;
            }
        }
    }

    void ByteRegUI(const char *name, uint8_t value) {
        ImGui::Text("%s=", name);
        ImGui::SameLine(0, 0);
        ImGui::Text("%s%02x", g_hex, value);
        if (ImGui::IsItemHovered()) {
            ImGui::BeginTooltip();
            this->ByteRegPopupContentsUI(value);
            ImGui::EndTooltip();
        }
    }

    void ByteRegPopupContentsUI(uint8_t value) {
        ImGui::Text("% 3d %3uu %s%02x %s%s", (int8_t)value, value, g_hex, value, g_bin, BINARY_BYTE_STRINGS[value]);
    }

    void WordRegUI(const char *name, M6502Word value) {
        ImGui::Text("%s=", name);
        ImGui::SameLine(0, 0);
        ImGui::Text("%s%04x", g_hex, value.w);
    }

    void StepOver() {
        m_beeb_window->DebugStepOver(m_dso);
    }

    void StepIn() {
        m_beeb_window->DebugStepIn(m_dso);
    }

    bool IsRunEnabled() const {
        return m_beeb_window->DebugIsRunEnabled();
    }
};

const char DisassemblyDebugWindow::IND_PREFIX[] = " --> ";

std::unique_ptr<SettingsUI> CreateHostDisassemblyDebugWindow(BeebWindow *beeb_window,
                                                             bool initial_track_pc) {
    auto ui = CreateDebugUI<DisassemblyDebugWindow>(beeb_window);

    ui->SetTrackPC(initial_track_pc);

    return ui;
}

std::unique_ptr<SettingsUI> CreateParasiteDisassemblyDebugWindow(BeebWindow *beeb_window,
                                                                 bool initial_track_pc) {
    auto ui = CreateParasiteDebugUI<DisassemblyDebugWindow>(beeb_window);

    ui->SetTrackPC(initial_track_pc);

    return ui;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

class CRTCDebugWindow : public DebugUI {
  public:
  protected:
    void DoImGui2() override {
        const CRTC *c = m_beeb_state->DebugGetCRTC();
        if (!c) {
            ImGui::TextUnformatted("No CRTC");
            return;
        }

        uint16_t cursor_address = this->GetBeebAddressFromCRTCAddress(c->m_registers.bits.cursorh, c->m_registers.bits.cursorl);
        uint16_t display_address = this->GetBeebAddressFromCRTCAddress(c->m_registers.bits.addrh, c->m_registers.bits.addrl);
        uint16_t char_addr = this->GetBeebAddressFromCRTCAddress(c->m_st.char_addr.b.h, c->m_st.char_addr.b.l);
        uint16_t line_addr = this->GetBeebAddressFromCRTCAddress(c->m_st.line_addr.b.h, c->m_st.line_addr.b.l);
        uint16_t next_line_addr = this->GetBeebAddressFromCRTCAddress(c->m_st.next_line_addr.b.h, c->m_st.next_line_addr.b.l);

        if (ImGui::CollapsingHeader("Register Values")) {
            ImGui::Text("Address = %s%02x %03u", g_hex, c->m_address, c->m_address);
            for (size_t i = 0; i < 18; ++i) {
                ImGui::Text("R%zu = %s%02x %03u %s%s", i, g_hex, c->m_registers.values[i], c->m_registers.values[i], g_bin, BINARY_BYTE_STRINGS[c->m_registers.values[i]]);
            }
            ImGui::Separator();
        }

        ImGui::Text("H Displayed = %u, Total = %u", c->m_registers.bits.nhd, c->m_registers.bits.nht);
        ImGui::Text("V Displayed = %u, Total = %u", c->m_registers.bits.nvd, c->m_registers.bits.nvt);
        ImGui::Text("Scanlines = %u * %u + %u = %u", c->m_registers.bits.nvd, c->m_registers.bits.nr + 1, c->m_registers.bits.nadj, c->m_registers.bits.nvd * (c->m_registers.bits.nr + 1) + c->m_registers.bits.nadj);
        ImGui::Text("Address = %s%04x", g_hex, display_address);
        ImGui::Text("(Wrap Adjustment = %s%04x)", g_hex, BBCMicro::SCREEN_WRAP_ADJUSTMENTS[m_beeb_state->addressable_latch.bits.screen_base] << 3);
        ImGui::Separator();
        ImGui::Text("HSync Pos = %u, Width = %u", c->m_registers.bits.nhsp, c->m_registers.bits.nsw.bits.wh);
        ImGui::Text("VSync Pos = %u, Width = %u", c->m_registers.bits.nvsp, c->m_registers.bits.nsw.bits.wv);
        ImGui::Text("Interlace Sync = %s, Video = %s", BOOL_STR(c->m_registers.bits.r8.bits.s), BOOL_STR(c->m_registers.bits.r8.bits.v));
        ImGui::Text("Delay Mode = %s", DELAY_NAMES[c->m_registers.bits.r8.bits.d]);
        ImGui::Separator();
        ImGui::Text("Cursor Start = %u, End = %u, Mode = %s", c->m_registers.bits.ncstart.bits.start, c->m_registers.bits.ncend, GetCRTCCursorModeEnumName(c->m_registers.bits.ncstart.bits.mode));
        ImGui::Text("Cursor Delay Mode = %s", DELAY_NAMES[c->m_registers.bits.r8.bits.c]);
        ImGui::Text("Cursor Address = %s%04x", g_hex, cursor_address);
        ImGui::Separator();
        ImGui::Text("Column = %u, hdisp=%s", c->m_st.column, BOOL_STR(c->m_st.hdisp));
        ImGui::Text("Row = %u, Raster = %u, vdisp=%s", c->m_st.row, c->m_st.raster, BOOL_STR(c->m_st.vdisp));
        ImGui::Text("Char address = %s%04X (CRTC) / %s%04X (BBC)", g_hex, c->m_st.char_addr.w, g_hex, char_addr);
        ImGui::Text("Line address = %s%04X (CRTC) / %s%04X (BBC)", g_hex, c->m_st.line_addr.w, g_hex, line_addr);
        ImGui::Text("Next line address = %s%04X (CRTC) / %s%04X (BBC)", g_hex, c->m_st.next_line_addr.w, g_hex, next_line_addr);
        ImGui::Text("DISPEN queue = %s%s", g_bin, BINARY_BYTE_STRINGS[c->m_st.skewed_display]);
        ImGui::Text("CUDISP queue = %s%s", g_bin, BINARY_BYTE_STRINGS[c->m_st.skewed_cudisp]);
        ImGui::Text("VSync counter = %d", c->m_st.vsync_counter);
        ImGui::Text("HSync counter = %d", c->m_st.hsync_counter);
        ImGui::Text("VAdj counter = %d", c->m_st.vadj_counter);
        ImGui::Text("check_vadj = %s", BOOL_STR(c->m_st.check_vadj));
        ImGui::Text("in_vadj = %s", BOOL_STR(c->m_st.in_vadj));
        ImGui::Text("end_of_vadj_latched = %s", BOOL_STR(c->m_st.end_of_vadj_latched));
        ImGui::Text("had_vsync_this_row = %s", BOOL_STR(c->m_st.had_vsync_this_row));
        ImGui::Text("end_of_main_latched = %s", BOOL_STR(c->m_st.end_of_main_latched));
        ImGui::Text("do_even_frame_logic = %s", BOOL_STR(c->m_st.do_even_frame_logic));
        ImGui::Text("first_scanline = %s", BOOL_STR(c->m_st.first_scanline));
        ImGui::Text("in_dummy_raster = %s", BOOL_STR(c->m_st.in_dummy_raster));
        ImGui::Text("end_of_frame_latched = %s", BOOL_STR(c->m_st.end_of_frame_latched));
        ImGui::Text("cursor = %s", BOOL_STR(c->m_st.cursor));
    }

  private:
    static const char *const INTERLACE_NAMES[];
    static const char *const DELAY_NAMES[];

    uint16_t GetBeebAddressFromCRTCAddress(uint8_t h, uint8_t l) {
        M6502Word addr;
        addr.b.h = h;
        addr.b.l = l;

        if (addr.w & 0x2000) {
            uint16_t base = 0x7c00;
            if (!(addr.w >> 11 & 1)) {
                if (CanDisplayTeletextAt3C00(m_beeb_state->type->type_id)) {
                    base = 0x3c00;
                }
            }

            return (addr.w & 0x3ff) | base;
        } else {
            if (addr.w & 0x1000) {
                addr.w -= BBCMicro::SCREEN_WRAP_ADJUSTMENTS[m_beeb_state->addressable_latch.bits.screen_base];
                addr.w &= ~0x1000u;
            }

            return addr.w << 3;
        }
    }
};

const char *const CRTCDebugWindow::INTERLACE_NAMES[] = {"Normal", "Normal", "Interlace sync", "Interlace sync+video"};

const char *const CRTCDebugWindow::DELAY_NAMES[] = {"0", "1", "2", "Disabled"};

std::unique_ptr<SettingsUI> CreateCRTCDebugWindow(BeebWindow *beeb_window) {
    return CreateDebugUI<CRTCDebugWindow>(beeb_window, ImVec2(375, 450));
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

class VideoULADebugWindow : public DebugUI {
  public:
  protected:
    void DoImGui2() override {
        //VideoULA::Control control;
        //uint8_t palette[16];
        //VideoDataPixel nula_palette[16];
        //uint8_t nula_flash[16];
        //uint8_t nula_direct_palette;
        //uint8_t nula_disable_a1;
        //uint8_t nula_scroll_offset;
        //uint8_t nula_blanking_size;
        //VideoULA::NuLAAttributeMode nula_attribute_mode;
        //bool nula;

        //{
        //    std::unique_lock<Mutex> lock;
        //    const BBCMicro *m = m_beeb_thread->LockBeeb(&lock);

        //    const VideoULA *u = m->DebugGetVideoULA();

        //    control = u->control;
        //    memcpy(palette, u->m_palette, 16);
        //    memcpy(nula_palette, u->output_palette, 16 * sizeof(VideoDataPixel));
        //    memcpy(nula_flash, u->m_flash, 16);
        //    nula_direct_palette = u->m_direct_palette;
        //    nula_disable_a1 = u->m_disable_a1;
        //    nula_scroll_offset = u->m_scroll_offset;
        //    nula_blanking_size = u->m_blanking_size;
        //    nula_attribute_mode = u->m_attribute_mode;
        //    nula = u->nula;
        //}

        const VideoULA *u = m_beeb_state->DebugGetVideoULA();
        if (!u) {
            ImGui::TextUnformatted("No video ULA");
            return;
        }

        if (ImGui::CollapsingHeader("Register Values")) {
            ImGui::Text("Control = %s%02x %03u %s%s", g_hex, u->control.value, u->control.value, g_bin, BINARY_BYTE_STRINGS[u->control.value]);
            for (size_t i = 0; i < 16; ++i) {
                uint8_t p = u->m_palette[i];
                ImGui::Text("Palette[%zu] = %s%01x %02u %s%s ", i, g_hex, p, p, g_bin, BINARY_BYTE_STRINGS[p] + 4);

                uint8_t colour = p & 7;
                if (p & 8) {
                    if (u->control.bits.flash) {
                        colour ^= 7;
                    }
                }

                ImGui::SameLine();

                ImGui::ColorButton(COLOUR_NAMES[colour], COLOUR_COLOURS[colour]);

                ImGui::SameLine();

                if (p & 8) {
                    ImGui::Text("(%s/%s)", COLOUR_NAMES[p & 7], COLOUR_NAMES[(p & 7) ^ 7]);
                } else {
                    ImGui::Text("(%s)", COLOUR_NAMES[colour]);
                }
            }
            ImGui::Separator();
        }

        ImGui::Text("Flash colour = %u", u->control.bits.flash);
        ImGui::Text("Teletext output = %s", BOOL_STR(u->control.bits.teletext));
        ImGui::Text("Chars per line = %u", (1 << u->control.bits.line_width) * 10);
        ImGui::Text("6845 clock = %u MHz", 1 + u->control.bits.fast_6845);
        ImGui::Text("Cursor Shape = %s", CURSOR_SHAPES[u->control.bits.cursor]);

        for (uint8_t i = 0; i < 16; i += 4) {
            ImGui::Text("Palette:");
            ImGuiStyleVarPusher vpusher(ImGuiStyleVar_FramePadding, ImVec2(0.f, 0.f));

            for (uint8_t j = 0; j < 4; ++j) {
                uint8_t index = i + j;
                uint8_t entry = u->m_palette[index];
                ImGuiIDPusher id_pusher(index);

                uint8_t colour = entry & 7;
                if (entry & 8) {
                    if (u->control.bits.flash) {
                        colour ^= 7;
                    }
                }

                ImGui::SameLine();
                ImGui::Text(" %x=%x", index, entry);
                ImGui::SameLine();
                ImGui::ColorButton(COLOUR_NAMES[colour], COLOUR_COLOURS[colour]);
            }
        }

        ImGuiTreeNodeFlags nula_section_flags = 0;
        if (!u->m_disable_a1) {
            nula_section_flags |= ImGuiTreeNodeFlags_DefaultOpen;
        }

        if (u->nula) {
            if (ImGui::CollapsingHeader("Video NuLA", nula_section_flags)) {
                ImGui::Text("Enabled: %s", BOOL_STR(!u->m_disable_a1));

                ImGui::Text("Palette mode: %s", u->m_logical_mode ? "Logical" : "Physical");
                ImGui::Text("Scroll offset: %u", u->m_scroll_offset);
                ImGui::Text("Blanking size: %u", u->m_blanking_size);
                ImGui::Text("Attribute mode: %d", u->m_attribute_mode);
                ImGui::Text("Text attribute mode: %s", BOOL_STR(u->m_text_attribute_mode));

                for (uint8_t i = 0; i < 16; i += 4) {
                    ImGui::Text("Palette:");

                    ImGuiStyleVarPusher var_pusher(ImGuiStyleVar_FramePadding, ImVec2(0.f, 0.f));

                    for (uint8_t j = 0; j < 4; ++j) {
                        uint8_t index = i + j;
                        const VideoDataPixel *e = &u->output_palette[index];

                        ImGuiIDPusher id_pusher(index);

                        ImGui::SameLine();
                        ImGui::Text(" %x=%x%x%x", index, e->bits.r, e->bits.g, e->bits.b);

                        ImGui::SameLine();
                        ImGui::ColorButton("",
                                           ImVec4(e->bits.r / 15.f,
                                                  e->bits.g / 15.f,
                                                  e->bits.b / 15.f,
                                                  1.f),
                                           ImGuiColorEditFlags_NoAlpha);
                    }
                }
            }
        }
    }

  private:
    static const char *const CURSOR_SHAPES[];
};

const char *const VideoULADebugWindow::CURSOR_SHAPES[] = {
    "....", ".**.", ".*..", ".***", "*...", "*.**", "**..", "****"};

std::unique_ptr<SettingsUI> CreateVideoULADebugWindow(BeebWindow *beeb_window) {
    return CreateDebugUI<VideoULADebugWindow>(beeb_window, ImVec2(356, 400));
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

class R6522DebugWindow : public DebugUI {
  public:
    R6522DebugWindow() {
        this->SetDefaultSize(ImVec2(422, 450));
    }

  protected:
    void DoRegisterValuesGui(const R6522 &via, const std::shared_ptr<const BBCMicroDebugState> &debug_state, R6522::IRQ BBCMicroHardwareDebugState::*irq_mptr) {
        this->DoPortRegisterValuesGui('A', via.a);
        this->DoPortRegisterValuesGui('B', via.b);

        M6502Word t1l;
        t1l.b.l = via.m_t1ll;
        t1l.b.h = via.m_t1lh;

        ImGui::Text("T1 : %s%04x %05d %s%s%s", g_hex, via.m_t1, via.m_t1, g_bin, BINARY_BYTE_STRINGS[via.m_t1 >> 8 & 0xff], BINARY_BYTE_STRINGS[via.m_t1 & 0xff]);
        ImGui::Text("T1L: %s%04x %05d %s%s%s", g_hex, t1l.w, t1l.w, g_bin, BINARY_BYTE_STRINGS[t1l.b.h], BINARY_BYTE_STRINGS[t1l.b.l]);
        ImGui::Text("T2 : %s%04x %05d %s%s%s", g_hex, via.m_t2.w, via.m_t2.w, g_bin, BINARY_BYTE_STRINGS[via.m_t2.b.h], BINARY_BYTE_STRINGS[via.m_t2.b.l]);
        ImGui::Text("SR : %s%02x %03d %s%s", g_hex, via.m_sr, via.m_sr, g_bin, BINARY_BYTE_STRINGS[via.m_sr]);
        ImGui::Text("ACR: PA latching = %s", BOOL_STR(via.m_acr.bits.pa_latching));
        ImGui::Text("ACR: PB latching = %s", BOOL_STR(via.m_acr.bits.pb_latching));
        ImGui::Text("ACR: Shift mode = %s (%u)", ACR_SHIFT_MODES[via.m_acr.bits.sr], via.m_acr.bits.sr);
        ImGui::Text("ACR: T2 mode = %s", via.m_acr.bits.t2_count_pb6 ? "Count PB6 pulses" : "Timed interrupt");
        ImGui::Text("ACR: T1 continuous = %s, output PB7 = %s", BOOL_STR(via.m_acr.bits.t1_continuous), BOOL_STR(via.m_acr.bits.t1_output_pb7));
        ImGui::Text("PCR: CA1 = %cve edge", via.m_pcr.bits.ca1_pos_irq ? '+' : '-');
        ImGui::Text("PCR: CA2 = %s", PCR_CONTROL_MODES[via.m_pcr.bits.ca2_mode]);
        ImGui::Text("PCR: CB1 = %cve edge", via.m_pcr.bits.cb1_pos_irq ? '+' : '-');
        ImGui::Text("PCR: CB2 = %s", PCR_CONTROL_MODES[via.m_pcr.bits.cb2_mode]);

        ImGui::Text("     [%-3s][%-3s][%-3s][%-3s][%-3s][%-3s][%-3s]", IRQ_NAMES[6], IRQ_NAMES[5], IRQ_NAMES[4], IRQ_NAMES[3], IRQ_NAMES[2], IRQ_NAMES[1], IRQ_NAMES[0]);
        ImGui::Text("IFR:  %2u   %2u   %2u   %2u   %2u   %2u   %2u", via.ifr.value & 1 << 6, via.ifr.value & 1 << 5, via.ifr.value & 1 << 4, via.ifr.value & 1 << 3, via.ifr.value & 1 << 2, via.ifr.value & 1 << 1, via.ifr.value & 1 << 0);
        ImGui::Text("IER:  %2u   %2u   %2u   %2u   %2u   %2u   %2u", via.ier.value & 1 << 6, via.ier.value & 1 << 5, via.ier.value & 1 << 4, via.ier.value & 1 << 3, via.ier.value & 1 << 2, via.ier.value & 1 << 1, via.ier.value & 1 << 0);

        if (!!debug_state) {
            ImGui::Separator();

            bool changed = false;

            BBCMicroHardwareDebugState hw = debug_state->hw;
            R6522::IRQ *irq = &(hw.*irq_mptr);

            ImGui::Text("Break: ");

            for (uint8_t i = 0; i < 7; ++i) {
                uint8_t bit = 6 - i;
                uint8_t mask = 1 << bit;

                ImGui::SameLine();

                bool value = !!(irq->value & mask);
                if (ImGui::Checkbox(IRQ_NAMES[bit], &value)) {
                    irq->value &= ~mask;
                    if (value) {
                        irq->value |= mask;
                    }
                    changed = true;
                }
            }

            if (changed) {
                m_beeb_thread->Send(std::make_shared<BeebThread::CallbackMessage>(
                    [hw](BBCMicro *m) -> void {
                        m->SetHardwareDebugState(hw);
                    }));
            }
        }
    }

  private:
    void DoPortRegisterValuesGui(char port, const R6522::Port &p) {
        ImGui::Text("Port %c: Pins = %s%02x %03d %s%s", port, g_hex, p.p, p.p, g_bin, BINARY_BYTE_STRINGS[p.p]);
        ImGui::Text("Port %c: DDR%c = %s%02x %03d %s%s", port, port, g_hex, p.ddr, p.ddr, g_bin, BINARY_BYTE_STRINGS[p.ddr]);
        ImGui::Text("Port %c: OR%c  = %s%02x %03d %s%s", port, port, g_hex, p.or_, p.or_, g_bin, BINARY_BYTE_STRINGS[p.or_]);
        ImGui::Text("Port %c: C%c1 = %s C%c2 = %s", port, port, BOOL_STR(p.c1), port, BOOL_STR(p.c2));
    }

    static const char *const ACR_SHIFT_MODES[];
    static const char *const PCR_CONTROL_MODES[];
    static const char *const IRQ_NAMES[];
};

// indexed by bit
const char *const R6522DebugWindow::IRQ_NAMES[] = {
    "CA2",
    "CA1",
    "SR",
    "CB2",
    "CB1",
    "T2",
    "T1",
};

const char *const R6522DebugWindow::ACR_SHIFT_MODES[] = {
    "Off",
    "In, T2",
    "In, clock",
    "In, CB1",
    "Out, free, T2",
    "Out, T2",
    "Out, clock",
    "Out, CB1",
};

const char *const R6522DebugWindow::PCR_CONTROL_MODES[] = {
    "Input -ve edge",
    "Indep. IRQ input -ve edge",
    "Input +ve edge",
    "Indep. IRQ input +ve edge",
    "Handshake output",
    "Pulse output",
    "Low output",
    "High output",
};

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

class SystemVIADebugWindow : public R6522DebugWindow {
  public:
  protected:
    void DoImGui2() override {
        const R6522 *system_via = m_beeb_state->DebugGetSystemVIA();
        if (!system_via) {
            ImGui::TextUnformatted("No system VIA");
            return;
        }

        const MC146818 *rtc = m_beeb_state->DebugGetRTC();
        const PCD8572 *eeprom = m_beeb_state->DebugGetEEPROM();

        this->DoRegisterValuesGui(*system_via, m_beeb_debug_state, &BBCMicroHardwareDebugState::system_via_irq_breakpoints);

        ImGui::Separator();

        BBCMicroState::SystemVIAPB pb;
        pb.value = system_via->b.p;

        ImGui::Text("Port B inputs:");

        if (HasADC(m_beeb_state->type->type_id)) {
            ImGui::BulletText("Joystick 0 Fire = %s", BOOL_STR(!pb.bits.not_joystick0_fire));
            ImGui::BulletText("Joystick 1 Fire = %s", BOOL_STR(!pb.bits.not_joystick1_fire));
        }

        if (HasSpeech(m_beeb_state->type->type_id)) {
            ImGui::BulletText("Speech Ready = %u, IRQ = %u", pb.b_bits.speech_ready, pb.b_bits.speech_interrupt);
        }

        ImGui::Separator();

        ImGui::Text("Port B outputs:");

        ImGui::BulletText("Latch Bit = %u, Value = %u", pb.bits.latch_index, pb.bits.latch_value);

        if (rtc) {
            ImGui::BulletText("RTC CS = %u, AS = %u",
                              pb.m128_bits.rtc_chip_select,
                              pb.m128_bits.rtc_address_strobe);
            ImGui::BulletText("(FYI: RTC address register value = %u)", rtc->GetAddress());
        } else if (eeprom) {
            ImGui::BulletText("EEPROM clock = %u, data = %u", pb.mcompact_bits.clk, pb.mcompact_bits.data);
            ImGui::BulletText("(FYI: EEPROM address: %u (%s%02X))", eeprom->addr, g_hex, eeprom->addr);
        }

        ImGui::Separator();

        BBCMicroState::AddressableLatch latch = m_beeb_state->addressable_latch;
        ImGui::Text("Addressable latch:");
        ImGui::Text("Value: %s%s (%s%02x) (%03u)", g_bin, BINARY_BYTE_STRINGS[latch.value], g_hex, latch.value, latch.value);

        ImGui::BulletText("Keyboard Write = %s", BOOL_STR(!latch.bits.not_kb_write));
        ImGui::BulletText("Sound Write = %s", BOOL_STR(!latch.bits.not_sound_write));
        ImGui::BulletText("Screen Wrap Size = %s%04x", g_hex, BBCMicro::SCREEN_WRAP_ADJUSTMENTS[latch.bits.screen_base] << 3);
        ImGui::BulletText("Caps Lock LED = %s", BOOL_STR(latch.bits.caps_lock_led));
        ImGui::BulletText("Shift Lock LED = %s", BOOL_STR(latch.bits.shift_lock_led));

        if (rtc) {
            ImGui::BulletText("RTC Read = %u, DS = %u", latch.m128_bits.rtc_read, latch.m128_bits.rtc_data_strobe);
        } else {
            ImGui::BulletText("Speech Read = %u, Write = %u", latch.b_bits.speech_read, latch.b_bits.speech_write);
        }
    }

  private:
};

std::unique_ptr<SettingsUI> CreateSystemVIADebugWindow(BeebWindow *beeb_window) {
    return CreateDebugUI<SystemVIADebugWindow>(beeb_window);
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

class UserVIADebugWindow : public R6522DebugWindow {
  public:
  protected:
    void DoImGui2() override {
        const R6522 *user_via = m_beeb_state->DebugGetUserVIA();
        if (!user_via) {
            ImGui::TextUnformatted("No user VIA");
            return;
        }

        this->DoRegisterValuesGui(*user_via, m_beeb_debug_state, &BBCMicroHardwareDebugState::user_via_irq_breakpoints);
    }

  private:
};

std::unique_ptr<SettingsUI> CreateUserVIADebugWindow(BeebWindow *beeb_window) {
    return CreateDebugUI<UserVIADebugWindow>(beeb_window);
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

class NVRAMDebugWindow : public DebugUI {
  public:
  protected:
    void DoImGui2() override {
        if (const MC146818 *rtc = m_beeb_state->DebugGetRTC()) {
            this->DoNVRAMUI(rtc->m_regs.bits.ram, sizeof rtc->m_regs.bits.ram);
        } else if (const PCD8572 *eeprom = m_beeb_state->DebugGetEEPROM()) {
            this->DoNVRAMUI(eeprom->ram, sizeof eeprom->ram);
        } else {
            ImGui::Text("No non-volatile RAM");
        }
    }

  private:
    void
    DoNVRAMUI(const uint8_t *nvram, size_t nvram_size_bytes) const {
        if (ImGui::CollapsingHeader("NVRAM contents")) {
            for (size_t i = 0; i < nvram_size_bytes; ++i) {
                uint8_t value = nvram[i];
                ImGui::Text("%3zu. %3d %3uu %s%02x %s%s", i, value, value, g_hex, value, g_bin, BINARY_BYTE_STRINGS[value]);
            }
        }
        ImGui::Separator();

        if (nvram_size_bytes >= 50) {
            ImGui::Separator();
            ImGui::Text("Econet station number: %s%02X\n", g_hex, nvram[0]);
            ImGui::Separator();
            ImGui::Text("File server station number: %s%02X\n", g_hex, nvram[1]);
            ImGui::Separator();
            ImGui::Text("File server network number: %s%02X\n", g_hex, nvram[2]);
            ImGui::Separator();
            ImGui::Text("Printer server station number: %s%02X\n", g_hex, nvram[3]);
            ImGui::Separator();
            ImGui::Text("Printer server station number: %s%02X\n", g_hex, nvram[4]);
            ImGui::Separator();
            ImGui::Text("Default ROMs: Filing system: %d\n", nvram[5] & 15);
            ImGui::Text("              Language: %d\n", nvram[5] >> 4);
            ImGui::Separator();
            {
                char roms_str[17] = "0123456789ABCDEF";

                uint16_t tmp = nvram[6] | nvram[7] << 8;
                for (size_t i = 0; i < 16; ++i) {
                    if (!(tmp & 1 << i)) {
                        roms_str[i] = '_';
                    }
                }

                ImGui::Text("Inserted ROMs: %s", roms_str);
            }
            ImGui::Separator();
            ImGui::Text("EDIT ROM byte: %s%02X (%d)\n", g_hex, nvram[8], nvram[8]);
            ImGui::Separator();
            ImGui::Text("Telecommunication applications byte: %s%02X (%d)\n", g_hex, nvram[9], nvram[9]);
            ImGui::Separator();
            ImGui::Text("Default MODE: %d\n", nvram[10] & 7);
            ImGui::Text("Default Shadow RAM: %s\n", BOOL_STR(nvram[10] & 8));
            ImGui::Text("Default Interlace: %s\n", BOOL_STR((nvram[10] & 16) == 0));
            ImGui::Text("Default *TV: %d\n", (nvram[10] >> 5 & 3) - (nvram[10] >> 5 & 4));
            ImGui::Separator();
            ImGui::Text("Default FDRIVE: %d\n", nvram[11] & 7);
            ImGui::Text("Default Shift lock: %s\n", BOOL_STR(nvram[11] & 8));
            ImGui::Text("Default No lock: %s\n", BOOL_STR(nvram[11] & 16));
            ImGui::Text("Default Caps lock: %s\n", BOOL_STR(nvram[11] & 32));
            ImGui::Text("Default ADFS load dir: %s\n", BOOL_STR((nvram[11] & 64) == 0));
            // nvram[11] contrary to what NAUG says...
            ImGui::Text("Default drive: %s\n", nvram[11] & 128 ? "floppy drive" : "hard drive");
            ImGui::Separator();
            ImGui::Text("Keyboard auto-repeat delay: %d\n", nvram[12]);
            ImGui::Separator();
            ImGui::Text("Keyboard auto-repeat rate: %d\n", nvram[13]);
            ImGui::Separator();
            ImGui::Text("Printer ignore char: %d (0x%02X)\n", nvram[14], nvram[14]);
            ImGui::Separator();
            ImGui::Text("Tube on: %s\n", BOOL_STR(nvram[15] & 1));
            ImGui::Text("Use printer ignore char: %s\n", BOOL_STR((nvram[15] & 2) == 0));
            ImGui::Text("Serial baud rate index: %d\n", nvram[15] >> 2 & 7);
            ImGui::Text("Printer type: %d\n", nvram[15] >> 5 & 7);
            // 16 bit 0 unused
            ImGui::Separator();
            ImGui::Text("Default beep volume: %s\n", nvram[16] & 2 ? "loud" : "quiet");
            ImGui::Text("Default Tube: %s\n", nvram[16] & 4 ? "external" : "internal");
            ImGui::Text("Default scrolling: %s\n", nvram[16] & 8 ? "protected" : "enabled");
            ImGui::Text("Default boot mode: %s\n", nvram[16] & 16 ? "auto boot" : "no boot");
            ImGui::Text("Default serial data format: %d\n", nvram[16] >> 5 & 7);
            ImGui::Separator();
            ImGui::Text("Unused byte 17: %u (%s%02X)", nvram[17], g_hex, nvram[17]);
            ImGui::Separator();
            ImGui::Text("Compact joystick mode: %s", nvram[18] & 0x20 ? "Switched" : "Proportional");
            ImGui::Text("Compact STICK value: %d", nvram[18] & 0xf);
            ImGui::Separator();
            ImGui::Text("Compact country code: %u (%s%02X)", nvram[19], g_hex, nvram[19]);
        }
    }
};

std::unique_ptr<SettingsUI> CreateNVRAMDebugWindow(BeebWindow *beeb_window) {
    return CreateDebugUI<NVRAMDebugWindow>(beeb_window, ImVec2(400, 400));
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

class SN76489DebugWindow : public DebugUI {
  public:
  protected:
    void DoImGui2() override {
        const SN76489 *sn = m_beeb_state->DebugGetSN76489();
        if (!sn) {
            ImGui::TextUnformatted("No SN76489");
            return;
        };

        ImGui::Text("Write Enable: %s", BOOL_STR(!m_beeb_state->addressable_latch.bits.not_sound_write));

        for (int i = 0; i < 3; ++i) {
            const SN76489::ChannelValues *values = &sn->m_state.channels[i].values;

            ImGui::Text("Tone %d: vol=%-2d freq=%-5u (0x%04x) (%uHz)",
                        i, values->vol, values->freq, values->freq, GetHz(values->freq));
        }

        {
            const char *type;
            if (sn->m_state.channels[3].values.freq & 4) {
                type = "White";
            } else {
                type = "Periodic";
            }

            uint16_t sn_freq;
            const char *suffix = "";
            switch (sn->m_state.channels[3].values.freq & 3) {
            default:
            case 0:
                sn_freq = 0x10;
                break;

            case 1:
                sn_freq = 0x20;
                break;

            case 2:
                sn_freq = 0x40;
                break;

            case 3:
                suffix = " (Tone 2)";
                sn_freq = sn->m_state.channels[2].values.freq;
                break;
            }

            ImGui::Text("Noise : vol=%-2d freq=%-5u (0x%04x) (%uHz)",
                        sn->m_state.channels[3].values.vol, sn_freq, sn_freq, GetHz(sn_freq));
            ImGui::Text("        %s%s", type, suffix);
            ImGui::Text("        seed: %s%04x %s%s%s",
                        g_hex, sn->m_state.noise_seed,
                        g_bin, BINARY_BYTE_STRINGS[sn->m_state.noise_seed >> 8], BINARY_BYTE_STRINGS[sn->m_state.noise_seed & 0xff]);
        }
    }

  private:
    static uint32_t GetHz(uint16_t sn_freq) {
        if (sn_freq == 0) {
            sn_freq = 1024;
        }
        return 4000000u / (sn_freq * 32u);
    }
};

std::unique_ptr<SettingsUI> CreateSN76489DebugWindow(BeebWindow *beeb_window) {
    return CreateDebugUI<SN76489DebugWindow>(beeb_window, ImVec2(350, 150));
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

static const uint8_t ALL_USER_MEM_BIG_PAGES[16] = {};

class PagingDebugWindow : public DebugUI {
  public:
  protected:
    void DoImGui2() override {
        this->DoDebugPageOverrideImGui();

        PagingState paging = m_beeb_state->paging;
        (*m_beeb_state->type->apply_dso_fn)(&paging, m_dso);

        MemoryBigPageTables tables;
        uint32_t paging_flags;
        (*m_beeb_state->type->get_mem_big_page_tables_fn)(&tables, &paging_flags, paging);

        bool all_user = memcmp(tables.pc_mem_big_pages_set, ALL_USER_MEM_BIG_PAGES, 16) == 0;

        ImGui::Separator();

        ImGui::Columns(3, "paging_columns");

        ImGui::Text("Range");
        ImGui::NextColumn();
        ImGui::Text("User code sees...");
        ImGui::NextColumn();
        ImGui::Text("MOS code sees...");
        ImGui::NextColumn();

        ImGui::Separator();

        for (unsigned i = 0; i < 16; ++i) {
            ImGui::Text("%04x - %04x", i << 12, i << 12 | 0xfff);
            ImGui::NextColumn();

            this->DoTypeColumn(m_beeb_state->type, tables, 0, i);
            ImGui::NextColumn();

            if (all_user) {
                ImGui::TextUnformatted("N/A");
            } else {
                this->DoTypeColumn(m_beeb_state->type, tables, 1, i);
            }
            ImGui::NextColumn();
        }

        ImGui::Columns(1);

        ImGui::Separator();

        ImGui::Text("Display memory: %s", paging_flags & PagingFlags_DisplayShadow ? "Shadow RAM" : "Main RAM");

        if (all_user) {
            ImGui::TextUnformatted("Paging setup does not distinguish between user code and MOS code");
        } else {
            std::string regions;

            size_t a = 0;
            while (a < 16) {
                if (tables.pc_mem_big_pages_set[a]) {
                    size_t b = a;
                    while (b < 16 && tables.pc_mem_big_pages_set[b]) {
                        ++b;
                    }

                    if (!regions.empty()) {
                        regions += "; ";
                    }

                    regions += strprintf("%s%04zx - %s%04zx", g_hex, a << 12, g_hex, (b << 12) - 1);
                    a = b;
                } else {
                    ++a;
                }
            }

            ImGui::Text("MOS code regions: %s", regions.c_str());
        }
    }

  private:
    void DoTypeColumn(const std::shared_ptr<const BBCMicroType> &type, const MemoryBigPageTables &tables, unsigned index, unsigned mem_big_page_index) {
        BigPageIndex big_page_index = tables.mem_big_pages[index][mem_big_page_index];
        const BigPageMetadata *metadata = &type->big_pages_metadata[big_page_index.i];

        ImGuiIDPusher pusher(index * 16 + mem_big_page_index);
        ImGui::Text("%s (%s%04x)", metadata->description.c_str(), g_hex, metadata->addr);
        //, metadata->debug_flags_index.i);
        if (ImGui::IsItemHovered()) {
            if (ImGui::BeginTooltip()) {
                ImGui::Text("Index: %u", big_page_index.i);
                ImGui::Text("Address suffix: %s", metadata->codes[0]);
                //if (!(metadata->host_io_flags & HostIOFlag_NoIO)) {
                //    ImGui::Text("Address suffix (I/O): %s", metadata->minimal_io_codes);
                //}
                ImGui::Text("HostIOFlags: ITU=%s; IFJ=%s; TST=%s", BOOL_STR(metadata->host_io_flags & HostIOFlag_ITU), BOOL_STR(metadata->host_io_flags & HostIOFlag_IFJ), BOOL_STR(metadata->host_io_flags & HostIOFlag_TST));

                const BigPageMetadata *df_metadata = &type->big_pages_metadata[metadata->debug_flags_index.i];
                ImGui::Text("Debug flags index: %u (%s (%s%04x))", metadata->debug_flags_index.i, df_metadata->description.c_str(), g_hex, df_metadata->addr);

                ImGui::EndTooltip();
            }
        }
    }
};

std::unique_ptr<SettingsUI> CreatePagingDebugWindow(BeebWindow *beeb_window) {
    return CreateDebugUI<PagingDebugWindow>(beeb_window, ImVec2(475, 400));
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

struct PagingBrowserDebugWindowPersistentData {
    bool show_unused = false;
    bool show_debug_duplicates = false;
};
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(PagingBrowserDebugWindowPersistentData, show_unused, show_debug_duplicates);

class PagingBrowserDebugWindow : public DebugUI {
  public:
    PagingBrowserDebugWindow() {
        this->SetPersistentData(&m_persistent);
    }

  protected:
    void DoImGui2() override {
        ImGui::Checkbox("Show unused", &m_persistent.show_unused);
        ImGui::SameLine();
        ImGui::Checkbox("Show debug duplicates", &m_persistent.show_debug_duplicates);

        uint16_t seen_by_debug_index[NUM_BIG_PAGES] = {};

        if (ImGui::BeginTable("big_pages_table", 12, ImGuiTableFlags_Resizable | ImGuiTableFlags_Reorderable | ImGuiTableFlags_Hideable | ImGuiTableFlags_ScrollY)) {
            ImGui::TableSetupColumn("#", ImGuiTableColumnFlags_WidthFixed, 0.f);
            ImGui::TableSetupColumn("#x", ImGuiTableColumnFlags_WidthFixed, 0.f);
            ImGui::TableSetupColumn("D#", ImGuiTableColumnFlags_WidthFixed, 0.f);
            ImGui::TableSetupColumn("D#x", ImGuiTableColumnFlags_WidthFixed, 0.f);
            ImGui::TableSetupColumn("Codes", ImGuiTableColumnFlags_WidthFixed, 0.f);
            ImGui::TableSetupColumn("I/O Codes", ImGuiTableColumnFlags_WidthFixed, 0.f);
            ImGui::TableSetupColumn("Description", ImGuiTableColumnFlags_WidthFixed, 0.f);
            ImGui::TableSetupColumn("Addr", ImGuiTableColumnFlags_WidthFixed, 0.f);
            ImGui::TableSetupColumn("Parasite", ImGuiTableColumnFlags_WidthFixed, 0.f);
            ImGui::TableSetupColumn("Host I/O", ImGuiTableColumnFlags_WidthFixed, 0.f);
            ImGui::TableSetupColumn("DSO Clear", ImGuiTableColumnFlags_WidthFixed, 0.f);
            ImGui::TableSetupColumn("DSO Set", ImGuiTableColumnFlags_WidthFixed, 0.f);

            ImGui::TableSetupScrollFreeze(0, 1);
            ImGui::TableHeadersRow();

            for (BigPageIndex::Type big_page_index = 0; big_page_index < NUM_BIG_PAGES; ++big_page_index) {
                ImGuiIDPusher id_pusher(big_page_index);

                const BigPageMetadata *metadata = &m_beeb_state->type->big_pages_metadata[big_page_index];

                if (!m_persistent.show_debug_duplicates) {
                    if (metadata->debug_flags_index.i < NUM_BIG_PAGES) {
                        uint16_t *seen = &seen_by_debug_index[metadata->debug_flags_index.i];

                        ASSERT(metadata->host_io_flags < 16);
                        uint16_t mask = 1 << (metadata->host_io_flags & m_beeb_state->type->host_io_flags_mask);

                        if (*seen & mask) {
                            continue;
                        }

                        *seen |= mask;
                    }
                }

                if (!m_persistent.show_unused) {
                    if (metadata->addr == BigPageMetadata::INVALID_ADDR) {
                        continue;
                    }
                }

                ImGui::TableNextRow();

                // Index
                ImGui::TableNextColumn();
                ImGui::Text("%d", big_page_index);
                ImGui::TableNextColumn();
                ImGui::Text("0x%x", big_page_index);

                // Debug Index
                ImGui::TableNextColumn();
                ImGui::Text("%d", metadata->debug_flags_index.i);
                ImGui::TableNextColumn();
                ImGui::Text("0x%x", metadata->debug_flags_index.i);

                // Codes
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(metadata->codes[false]);

                // I/O Codes
                ImGui::TableNextColumn();
                if (metadata->host_io_flags & HostIOFlag_NoIO) {
                    ImGui::TextUnformatted("-");
                } else {
                    ImGui::TextUnformatted(metadata->io_codes_summary.c_str());
                }

                // Description
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(metadata->description.c_str());

                // Addr
                ImGui::TableNextColumn();
                if (metadata->addr == BigPageMetadata::INVALID_ADDR) {
                    ImGui::TextUnformatted("-");
                } else {
                    ImGui::Text("%s%04x", g_hex, metadata->addr);
                }

                // Parasite
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(metadata->is_parasite ? "yes" : "no");

                // Host I/O
                ImGui::TableNextColumn();
                if (metadata->host_io_flags & HostIOFlag_NoIO) {
                    ImGui::TextUnformatted("-");
                } else {
                    char description[100];
                    snprintf(description, sizeof description, "%s+%s%s",
                             metadata->host_io_flags & HostIOFlag_IFJ ? "IFJ" : "XFJ",
                             metadata->host_io_flags & HostIOFlag_ITU ? "ITU" : "XTU",
                             metadata->host_io_flags & HostIOFlag_TST ? "+TST" : "");
                    ImGui::TextUnformatted(description);
                }

                ImGui::TableNextColumn();
                ImGui::TextUnformatted(GetDSODescription(~metadata->dso_mask).c_str());

                ImGui::TableNextColumn();
                ImGui::TextUnformatted(GetDSODescription(metadata->dso_value).c_str());
            }

            ImGui::EndTable();
        }
    }

  private:
    PagingBrowserDebugWindowPersistentData m_persistent;
};

std::unique_ptr<SettingsUI> CreatePagingBrowserDebugWindow(BeebWindow *beeb_window) {
    return CreateDebugUI<PagingBrowserDebugWindow>(beeb_window, ImVec2(475, 400));
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

class BreakpointsDebugWindow : public DebugUI {
  public:
  protected:
    void DoImGui2() override {
        bool changed = false;

        if (m_beeb_debug_state) {
            if (m_beeb_debug_state->CopyDebugFlags(m_debug_flags, &m_breakpoints_change_counter)) {
                ++m_num_updates;
                changed = true;
            }
        }

        if (changed) {
            this->Update();
        }

#if BUILD_TYPE_Debug
        ImGui::Text("size=%zu", sizeof *this);
        ImGui::Text("%" PRIu64 " update(s)", m_num_updates);

        if (ImGui::Button("Populate")) {
            for (size_t i = 0; i < 100; ++i) {
                M6502Word addr = {(uint16_t)i};
                m_beeb_thread->Send(std::make_shared<BeebThread::DebugSetAddressDebugFlags>(addr,
                                                                                            0,
                                                                                            (uint8_t)BBCMicroByteDebugFlag_BreakExecute));
            }
        }

        ImGui::Checkbox("Debug info", &m_debug);

#endif

        int num_rows = (int)m_breakpoints.size();
        float line_height = ImGui::GetTextLineHeight();
        {
            ImGui::BeginChild("##scrolling", ImVec2(0, 0), false, ImGuiWindowFlags_NoMove);

            int num_columns = 2;
#if BUILD_TYPE_Debug
            if (m_debug) {
                ++num_columns;
            }
#endif
            ImGui::Columns(num_columns, "breakpoints_columns");

            ImGuiListClipper clipper;
            clipper.Begin(num_rows, line_height);
            while (clipper.Step()) {
                for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
                    uint32_t debug_flag_index = m_breakpoints[(size_t)i];

                    if (BBCMicroDebugState::IsAddressDebugFlagIndex(debug_flag_index)) {
                        M6502Word addr;
                        uint32_t dso;
                        BBCMicroDebugState::GetDetailsFromAddressDebugFlagIndex(&addr, &dso, debug_flag_index);

                        const char *system = dso & BBCMicroDebugStateOverride_Parasite ? "Parasite" : "Host";

                        if (uint8_t *flags = this->Row(debug_flag_index, "%s%04x %s", g_hex, addr.w, system)) {
                            m_beeb_thread->Send(std::make_shared<BeebThread::DebugSetAddressDebugFlags>(addr, dso, *flags));
                        }
                    } else {
                        BigPageIndex big_page_index;
                        uint16_t big_page_offset;
                        BBCMicroDebugState::GetDetailsFromByteDebugFlagIndex(&big_page_index, &big_page_offset, debug_flag_index);

                        const BigPageMetadata *metadata = &m_beeb_state->type->big_pages_metadata[big_page_index.i];

                        const char *address_suffix = GetAlignedAddressSuffixForOffset(metadata, {big_page_offset});

                        if (uint8_t *flags = this->Row(debug_flag_index, "%s%04x%c%s", g_hex, metadata->addr + big_page_offset, ADDRESS_SUFFIX_SEPARATOR, address_suffix)) {
                            m_beeb_thread->Send(std::make_shared<BeebThread::DebugSetByteDebugFlags>(big_page_index, big_page_offset, *flags));
                        }
                    }
                }
            }

            ImGui::EndChild();
        }
    }

  private:
#if BUILD_TYPE_Debug
    bool m_debug = false;
#endif

    uint64_t m_breakpoints_change_counter = 0;
    uint64_t m_num_updates = 0;

    // This is quite a large object, by BBC standards at least.
    uint8_t m_debug_flags[BBCMicroDebugState::NUM_DEBUG_FLAGS] = {};

    // The retain flag indicates that the byte should be listed even if there's
    // no breakpoint set. This prevents rows disappearing when you untick all
    // the entries.
    std::bitset<BBCMicroDebugState::NUM_DEBUG_FLAGS> m_debug_flags_retain;

    std::vector<uint32_t> m_breakpoints;

    uint8_t *PRINTF_LIKE(3, 4) Row(uint32_t debug_flag_index, const char *fmt, ...) {
        ImGuiIDPusher pusher(debug_flag_index);

        bool changed = false;

        va_list v;
        va_start(v, fmt);
        ImGui::TextV(fmt, v);
        va_end(v);

        ImGui::NextColumn();

#if BUILD_TYPE_Debug
        if (m_debug) {
            ImGui::Text("%u (0x%x)", (unsigned)debug_flag_index, (unsigned)debug_flag_index);

            ImGui::NextColumn();
        }
#endif

        uint8_t *flags = &m_debug_flags[debug_flag_index];

        if (ImGuiCheckboxFlags("Read", flags, BBCMicroByteDebugFlag_BreakRead)) {
            changed = true;
        }

        ImGui::SameLine();

        if (ImGuiCheckboxFlags("Write", flags, BBCMicroByteDebugFlag_BreakWrite)) {
            changed = true;
        }

        ImGui::SameLine();

        if (ImGuiCheckboxFlags("Execute", flags, BBCMicroByteDebugFlag_BreakExecute)) {
            changed = true;
        }

        if (changed) {
            // Set the retain flag. It's a bit weird to have a row disappear
            // after manipulating it via this UI.
            m_debug_flags_retain[debug_flag_index] = true;
        }

        if (*flags == 0) {
            // Allow explicit row removal.
            ImGui::SameLine();

            if (ImGui::Button("x")) {
                m_debug_flags_retain[debug_flag_index] = false;

                // and force an update.
                m_breakpoints_change_counter = 0;
            }
        }

        ImGui::NextColumn();

        if (changed) {
            return flags;
        } else {
            return nullptr;
        }
    }

    //    static inline bool BreakpointLessThanByAddress(const Breakpoint &a,
    //                                                   const Breakpoint &b)
    //    {
    //        uint32_t a_value=(uint32_t)a.big_page<<16|a.offset;
    //        uint32_t b_value=(uint32_t)b.big_page<<16|b.offset;
    //
    //        return a_value<b_value;
    //    }

    void Update() {
        m_breakpoints.clear();

        for (uint32_t i = 0; i < BBCMicroDebugState::NUM_DEBUG_FLAGS; ++i) {
            if (m_debug_flags[i] || m_debug_flags_retain[i]) {
                m_breakpoints.push_back(i);
            }
        }
    }
};

std::unique_ptr<SettingsUI> CreateBreakpointsDebugWindow(BeebWindow *beeb_window) {
    return CreateDebugUI<BreakpointsDebugWindow>(beeb_window, ImVec2(450, 450));
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

#if VIDEO_TRACK_METADATA
class PixelMetadataUI : public DebugUI {
  public:
  protected:
    void DoImGui2() override {
        // do UI
        ImVec2 pos;

        // Take new clicked pos, if there is one.
        {
            std::optional<ImVec2> new_clicked_pos = m_beeb_window->TakeMouseClickTVPos();
            if (new_clicked_pos.has_value()) {
                m_clicked_pos = new_clicked_pos;
            }
        }

        // Get position to use. Bail if no useful position available.
        if (m_clicked_pos.has_value()) {
            pos = *m_clicked_pos;
        } else {
            std::optional<ImVec2> hover_pos = m_beeb_window->GetMouseHoverTVPos();
            if (hover_pos.has_value()) {
                pos = *hover_pos;
            } else {
                ImGui::TextUnformatted("No mouse position available");
                return;
            }
        }

        VideoDataUnit u;
        if (!m_beeb_window->GetVideoDataUnit(&u, pos)) {
            ImGui::TextUnformatted("No metadata available");
            return;
        }

        if (u.metadata.flags & VideoDataUnitMetadataFlag_HasAddress) {
            // The debug stuff is oriented around the CPU's view of memory,
            // but the video unit's address is from the CRTC's perspective.

            ImGui::Text("Display Address: %s%04x", g_hex, u.metadata.address);

            // Find big page for the display fetch. The first 16 big pages
            // are deliberately in the right order.
            M6502Word display_addr{u.metadata.address};
            const BigPageMetadata *metadata = &m_beeb_state->type->big_pages_metadata[display_addr.p.p];

            // Form the appropriate CPU address.
            M6502Word cpu_addr{(uint16_t)(metadata->addr + display_addr.p.o)};

            //M6502Word crtc_addr = {munit->unit.metadata.address};
            //const BigPageMetadata *metadata = &m_beeb_state->type->big_pages_metadata[crtc_addr.p.p];

            m_dso &= metadata->dso_mask;
            m_dso |= metadata->dso_value;

            //M6502Word cpu_addr = {(uint16_t)(metadata->addr + crtc_addr.p.o)};

            const char *address_suffix = GetMinimalAddressSuffixForOffset(metadata, cpu_addr);
            ImGui::Text("CPU Address: %s%04x%c%s", g_hex, cpu_addr.w, ADDRESS_SUFFIX_SEPARATOR, address_suffix);

            if (u.metadata.flags & VideoDataUnitMetadataFlag_HasCRTCAddress) {
                ImGui::Text("CRTC Address: %s%04x", g_hex, u.metadata.crtc_address);
            } else {
                ImGui::Text("CRTC Address: -");
            }

            const DebugBigPage *cpu_dbp = this->GetDebugBigPageForAddress(cpu_addr, false);
            this->DoBytePopupGui(cpu_dbp, cpu_addr);
        } else {
            ImGui::TextUnformatted("Address:");
        }

        if (u.metadata.flags & VideoDataUnitMetadataFlag_HasValue) {
            uint8_t x = u.metadata.value;

            const std::string *str = GetByteStringEscaped(x);

            ImGui::Text("Value: %-4s %-3u (%s%02x) (%s%s)", str->c_str(), x, g_hex, x, g_bin, BINARY_BYTE_STRINGS[x]);

            // <pre>
            // abcdefgh -> a b c d e f g h
            uint8_t p1[8] = {
                (uint8_t)(x >> 7),
                (uint8_t)(x >> 6 & 1),
                (uint8_t)(x >> 5 & 1),
                (uint8_t)(x >> 4 & 1),
                (uint8_t)(x >> 3 & 1),
                (uint8_t)(x >> 2 & 1),
                (uint8_t)(x >> 1 & 1),
                (uint8_t)(x & 1),
            };

            ImGui::Text("1 bpp: %u %u %u %u %u %u %u %u", p1[0], p1[1], p1[2], p1[3], p1[4], p1[5], p1[6], p1[7]);

            // abcdefgh -> ae bf cg dh
            uint8_t p2[4] = {
                (uint8_t)((x >> 6 & 2u) | (x >> 3 & 1u)),
                (uint8_t)((x >> 5 & 2u) | (x >> 2 & 1u)),
                (uint8_t)((x >> 4 & 2u) | (x >> 1 & 1u)),
                (uint8_t)((x >> 3 & 2u) | (x & 1u)),
            };

            ImGui::Text("2 bpp: %u %u %u %u", p2[0], p2[1], p2[2], p2[3]);

            // abcdefgh -> aceg bdfh
            uint8_t p4[2] = {
                (uint8_t)((x >> 4 & 8) | (x >> 3 & 4) | (x >> 2 & 2) | (x >> 1 & 1)),
                (uint8_t)((x >> 3 & 8) | (x >> 2 & 4) | (x >> 1 & 2) | (x & 1)),
            };

            ImGui::Text("4 bpp: %u %u", p4[0], p4[1]);
            ImGui::Text("4 bpp: %s%x %s%x", g_hex, p4[0], g_hex, p4[1]);

            ImGui::Text("Data type: %s", GetVideoDataTypeEnumName(u.pixels.pixels[0].bits.x));
        }

        ImGui::Text("%s cycle", u.metadata.flags & VideoDataUnitMetadataFlag_OddCycle ? "Odd" : "Even");

        ImGui::Text("6845:%s%s%s%s%s%s",
                    u.metadata.flags & VideoDataUnitMetadataFlag_6845DISPEN ? " DISPEN" : "",
                    u.metadata.flags & VideoDataUnitMetadataFlag_6845CUDISP ? " CUDISP" : "",
                    u.metadata.flags & VideoDataUnitMetadataFlag_6845Raster0 ? " Raster0" : "",
                    u.pixels.pixels[1].bits.x & VideoDataUnitFlag_HSync ? " HSync" : "",
                    u.pixels.pixels[1].bits.x & VideoDataUnitFlag_VSync ? " VSync" : "",
                    u.pixels.pixels[1].bits.x & VideoDataUnitFlag_Interlace ? " Interlace" : "");

        // Size of zoomed-in view. The highlight is 8x1 Mode 0 pixels, so,
        // ideally, width should be even and height should be odd.
        static constexpr int w = 24;
        static constexpr int h = 9;
        static_assert(w >= 8);

        ImVec2 pixel_size(20.f, 20.f);

        int pos_x = (int)pos.x / 8 * 8 - (w - 8) / 2;
        int pos_y = (int)pos.y - h / 2;

        ImRect uv;
        uv.Min.x = pos_x * TV_TEXTURE_PIXEL_DU;
        uv.Min.y = pos_y * TV_TEXTURE_PIXEL_DV;

        uv.Max.x = uv.Min.x + w * TV_TEXTURE_PIXEL_DU;
        uv.Max.y = uv.Min.y + h * TV_TEXTURE_PIXEL_DV;

        ImVec2 image_size(w * pixel_size.x, h * pixel_size.y);

        bool disable_arrows = !m_clicked_pos.has_value();

        const ImVec2 *spacing = &ImGui::GetStyle().ItemSpacing;
        float frame_height = ImGui::GetFrameHeight(); //width and height of (square) arrow button

        float y_arrows_x = spacing->x + frame_height + spacing->x + image_size.x * .5f - frame_height * .5f;
        float x_arrows_dy = image_size.y * .5f - ImGui::GetFrameHeight() * .5f;

        ImVec2 arrow_delta(8.f, 1.f);

        {
            ImGuiDisabledPusher pusher(disable_arrows);
            //ImGui::SetCursorPosX((image_size.x - ImGui::GetFrameHeight()) * .5f);
            ImGui::SetCursorPosX(y_arrows_x);

            if (ImGui::ArrowButton("###up", ImGuiDir_Up)) {
                if (m_clicked_pos->y - arrow_delta.y >= 0.f) {
                    m_clicked_pos->y -= arrow_delta.y;
                }
            }
        }

        ImRect image_rect;

        {
            float y = ImGui::GetCursorPosY();

            ImGui::SetCursorPosY(y + x_arrows_dy);

            {
                ImGuiDisabledPusher pusher(disable_arrows);
                if (ImGui::ArrowButton("###left", ImGuiDir_Left)) {
                    if (m_clicked_pos->x - arrow_delta.x >= 0.f) {
                        m_clicked_pos->x -= arrow_delta.x;
                    }
                }
            }

            ImGui::SameLine();

            ImGui::SetCursorPosY(y);

            ImGui::Image(m_beeb_window->m_imgui_stuff->GetImTextureID(m_beeb_window->m_tv_texture,
                                                                      ImGuiTextureFilter_Point),
                         image_size,
                         uv.Min,
                         uv.Max);

            image_rect = ImRect(ImGui::GetItemRectMin(), ImGui::GetItemRectMax());

            ImGui::SameLine();

            ImGui::SetCursorPosY(y + x_arrows_dy);

            {
                ImGuiDisabledPusher pusher(disable_arrows);

                if (ImGui::ArrowButton("###right", ImGuiDir_Right)) {
                    if (m_clicked_pos->x + arrow_delta.x < TV_TEXTURE_WIDTH) {
                        m_clicked_pos->x += arrow_delta.x;
                    }
                }
            }
        }

        {
            ImGuiDisabledPusher pusher(disable_arrows);
            ImGui::SetCursorPosX(y_arrows_x);

            if (ImGui::ArrowButton("###down", ImGuiDir_Down)) {
                if (m_clicked_pos->y + arrow_delta.y < TV_TEXTURE_HEIGHT) {
                    m_clicked_pos->y += arrow_delta.y;
                }
            }
        }

        ImVec2 image_centre = image_rect.GetCenter();

        ImU32 colour = ImGui::GetColorU32(ImU32(0xff800080));
        ImGuiWindow *window = ImGui::GetCurrentWindow();

        ImVec2 unit_half_size(4.f, .5f);
        unit_half_size *= pixel_size;

        window->DrawList->AddRect(image_centre - unit_half_size,
                                  image_centre + unit_half_size,
                                  colour);

        // TODO: pixel position from main display currently not very useful!
        // Should be driven by mouse hovering over the zoomed-in image.

        //ImGui::Text("Pixel position: (%.1f,%.1f)", pos.x, pos.y);

        if (m_clicked_pos.has_value()) {
            if (ImGui::Button("Unlock position")) {
                m_clicked_pos.reset();
            }
        }
    }

  private:
    std::optional<ImVec2> m_clicked_pos;
};
#endif

#if VIDEO_TRACK_METADATA
std::unique_ptr<SettingsUI> CreatePixelMetadataDebugWindow(BeebWindow *beeb_window) {
    return CreateDebugUI<PixelMetadataUI>(beeb_window, ImVec2(250, 120));
}
#endif

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

class StackDebugWindow : public DebugUI {
  public:
    StackDebugWindow() {
        this->SetDefaultSize(ImVec2(430, 475));
    }

  protected:
    void DoImGui2() override {
        if (this->IsStateUnavailableImGui()) {
            return;
        }

        this->DoDebugPageOverrideImGui();

        const M6502 *cpu = m_beeb_state->DebugGetM6502(m_dso);
        uint8_t s = cpu->s.b.l;

        const DebugBigPage *value_dbp = this->GetDebugBigPageForAddress({0}, false);

        if (ImGui::BeginTable("stack_table", 9, ImGuiTableFlags_Resizable | ImGuiTableFlags_Reorderable | ImGuiTableFlags_Hideable | ImGuiTableFlags_ScrollY)) {
            ImGui::TableSetupColumn("S", ImGuiTableColumnFlags_WidthFixed, 0.f);
            ImGui::TableSetupColumn("Int", ImGuiTableColumnFlags_WidthFixed, 0.f);
            ImGui::TableSetupColumn("Byte", ImGuiTableColumnFlags_WidthFixed, 0.f);
            ImGui::TableSetupColumn("Char", ImGuiTableColumnFlags_WidthFixed, 0.f);
            ImGui::TableSetupColumn("Hex", ImGuiTableColumnFlags_WidthFixed, 0.f);
            ImGui::TableSetupColumn("Bin", ImGuiTableColumnFlags_WidthFixed, 0.f);
            ImGui::TableSetupColumn("Addr", ImGuiTableColumnFlags_WidthFixed, 0.f);
            ImGui::TableSetupColumn("rts", ImGuiTableColumnFlags_WidthFixed, 0.f);
            ImGui::TableSetupColumn("jsr", ImGuiTableColumnFlags_WidthFixed, 0.f);

            ImGui::TableSetupScrollFreeze(0, 1);
            ImGui::TableHeadersRow();

            {
                ImVec4 disabled_colour = ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled);
                ImGuiStyleColourPusher colour_pusher;
                bool in_active_stack = true;

                for (int offset = 255; offset >= 0; --offset) {
                    ImGui::TableNextRow();

                    if (offset == s) {
                        ImGui::Separator();
                        colour_pusher.Push(ImGuiCol_Text, disabled_colour);
                        in_active_stack = false;
                    }

                    M6502Word value_addr = {(uint16_t)(0x100 + offset)};
                    uint8_t value = value_dbp->bp.r[value_addr.w];

                    ImGui::TableNextColumn();
                    ImGui::Text("%s%04x", g_hex, value_addr.w);
                    this->DoBytePopupGui(value_dbp, value_addr);

                    ImGui::TableNextColumn();
                    ImGui::Text("%4d", (int8_t)value);

                    ImGui::TableNextColumn();
                    ImGui::Text("%3u", value);

                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted(GetByteStringBBC(value)->c_str());

                    ImGui::TableNextColumn();
                    ImGui::Text("%s%02x", g_hex, value);

                    ImGui::TableNextColumn();
                    ImGui::Text("%s%s", g_bin, BINARY_BYTE_STRINGS[value]);

                    M6502Word addr;
                    addr.b.l = value;
                    addr.b.h = value_dbp->bp.r[0x100 + ((offset + 1) & 0xff)];

                    ImGuiIDPusher pusher(offset);

                    {
                        bool was_jsr = false;
                        ImGuiStyleColourPusher colour_pusher2;

                        if (in_active_stack) {
                            // Does this look like it was probably pushed by a jsr?
                            //
                            // (Paging can interfere with this! The paging overrides UI is
                            // available if you need it.)
                            uint8_t possible_jsr;
                            if (this->ReadByte(&possible_jsr, nullptr, nullptr, addr.w - 2, false).bits.got_value) {
                                if (possible_jsr == 0x20) {
                                    was_jsr = true;
                                }
                            }
                        }

                        ImGui::TableNextColumn();
                        this->AddressColumn("Address", addr, 0);

                        if (!was_jsr) {
                            colour_pusher2.Push(ImGuiCol_Text, disabled_colour);
                        }

                        ImGui::TableNextColumn();
                        this->AddressColumn("Return address", addr, 1);

                        ImGui::TableNextColumn();
                        this->AddressColumn("Call address", addr, -2);
                    }
                }
            }

            ImGui::EndTable();
        }
    }

  private:
    static const char ADDR_CONTEXT_POPUP_NAME[];

    void AddressColumn(const char *header, M6502Word addr, int delta) {
        ImGuiIDPusher id_pusher(delta);

        uint16_t actual_addr = (uint16_t)(addr.w + delta);

        ImGui::Text("%s%04x", g_hex, actual_addr);

        if (ImGui::IsMouseClicked(1)) {
            if (ImGui::IsItemHovered()) {
                ImGui::OpenPopup(ADDR_CONTEXT_POPUP_NAME);
            }
        }

        if (ImGui::BeginPopup(ADDR_CONTEXT_POPUP_NAME)) {
            {
                ImGuiStyleColourPusher colour_pusher;
                colour_pusher.PushDefault(ImGuiCol_Text);

                ImGuiHeader(header);

                const DebugBigPage *dbp = this->GetDebugBigPageForAddress({actual_addr}, false);
                this->DoByteDebugGui(dbp, {actual_addr});
            }
            ImGui::EndPopup();
        }
    }
};

const char StackDebugWindow::ADDR_CONTEXT_POPUP_NAME[] = "stack_addr_context_popup";

std::unique_ptr<SettingsUI> CreateHostStackDebugWindow(BeebWindow *beeb_window) {
    return CreateDebugUI<StackDebugWindow>(beeb_window);
}

std::unique_ptr<SettingsUI> CreateParasiteStackDebugWindow(BeebWindow *beeb_window) {
    return CreateParasiteDebugUI<StackDebugWindow>(beeb_window);
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

class TubeDebugWindow : public DebugUI {
  public:
    TubeDebugWindow() {
        this->SetDefaultSize(ImVec2(535, 450));

        for (uint8_t i = 0; i < TUBE_FIFO1_SIZE_BYTES; ++i) {
            snprintf(m_fifo1_header + i * 3, 4, "%-3u", i);
        }
    }

  protected:
    void DoImGui2() override {
        const Tube *tube = m_beeb_state->DebugGetTube();
        if (!tube) {
            ImGui::Text("No Tube");
            return;
        }

        ImGui::Checkbox("Sort FIFOs by index", &m_sort_by_index);

        ImGuiHeader("Tube Status");

        ImGui::BulletText("Parasite: IRQ=%d NMI=%d", tube->pirq.bits.pirq, tube->pirq.bits.pnmi);
        ImGui::BulletText("Host: IRQ=%d", tube->hirq.bits.hirq);
        ImGui::Text("Status: %s%02x (%s%s) (T=%d P=%d V=%d M=%d J=%d I=%d Q=%d)",
                    g_hex,
                    tube->status.value,
                    g_bin,
                    BINARY_BYTE_STRINGS[tube->status.value],
                    tube->status.bits.t,
                    tube->status.bits.p,
                    tube->status.bits.v,
                    tube->status.bits.m,
                    tube->status.bits.j,
                    tube->status.bits.i,
                    tube->status.bits.q);
        ImGui::BulletText("FIFO1: PIRQ=%s", BOOL_STR(tube->status.bits.i));
        ImGui::BulletText("FIFO3: PNMI=%s", BOOL_STR(tube->status.bits.m));
        ImGui::BulletText("FIFO4: PIRQ=%s HIRQ=%s", BOOL_STR(tube->status.bits.j), BOOL_STR(tube->status.bits.q));

        if (m_sort_by_index) {
            this->DoFIFO1P2HGui(tube);
            this->DoFIFO1H2PGui(tube);
            this->DoFIFO2P2HGui(tube);
            this->DoFIFO2H2PGui(tube);
            this->DoFIFO3P2HGui(tube);
            this->DoFIFO3H2PGui(tube);
            this->DoFIFO4P2HGui(tube);
            this->DoFIFO4H2PGui(tube);
        } else {
            this->DoFIFO1P2HGui(tube);
            this->DoFIFO2P2HGui(tube);
            this->DoFIFO3P2HGui(tube);
            this->DoFIFO4P2HGui(tube);
            this->DoFIFO1H2PGui(tube);
            this->DoFIFO2H2PGui(tube);
            this->DoFIFO3H2PGui(tube);
            this->DoFIFO4H2PGui(tube);
        }
    }

  private:
    static constexpr size_t FIFO1_STRING_SIZE = TUBE_FIFO1_SIZE_BYTES * 3 + 1;
    char m_fifo1_header[FIFO1_STRING_SIZE];
    bool m_sort_by_index = true;
    std::string m_ascii_buffer; //will size itself to fit automatically.

    void DoFIFO1P2HGui(const Tube *t) {
        this->Header(1, true);

        this->DoStatusImGui(1, true, t->pstatus1, t->hstatus1);

        char hex_buffer[FIFO1_STRING_SIZE], *hex = hex_buffer;

        m_ascii_buffer.clear();
        for (unsigned i = 0; i < t->p2h1_n; ++i) {
            uint8_t byte = t->p2h1[(t->p2h1_rindex + i) % TUBE_FIFO1_SIZE_BYTES];

            *hex++ = HEX_CHARS_LC[byte >> 4];
            *hex++ = HEX_CHARS_LC[byte & 0xf];
            *hex++ = ' ';

            m_ascii_buffer += *GetByteStringBBC(byte, &STRING_1_SPACE);
            m_ascii_buffer.push_back(' ');
            m_ascii_buffer.push_back(' ');
        }

        ASSERT(hex <= hex_buffer + sizeof hex_buffer);
        *hex = 0;

        ImGui::TextUnformatted(m_fifo1_header);
        ImGui::TextUnformatted(hex_buffer);
        ImGui::TextUnformatted(m_ascii_buffer.c_str());
    }

    void DoFIFO1H2PGui(const Tube *t) {
        this->Header(1, false);

        this->DoStatusImGui(1, false, t->pstatus1, t->hstatus1);

        this->DoLatchImGui(t->h2p1, t->pstatus1.bits.available);
    }

    void DoFIFO2P2HGui(const Tube *t) {
        this->Header(2, true);

        this->DoStatusImGui(2, true, t->pstatus2, t->hstatus2);

        this->DoLatchImGui(t->p2h2, t->hstatus2.bits.available);
    }

    void DoFIFO2H2PGui(const Tube *t) {
        this->Header(2, false);

        this->DoStatusImGui(2, false, t->pstatus2, t->hstatus2);

        this->DoLatchImGui(t->h2p2, t->pstatus2.bits.available);
    }

    void DoFIFO3P2HGui(const Tube *t) {
        this->Header(3, true);

        this->DoStatusImGui(3, true, t->pstatus3, t->hstatus3);

        this->DoFIFO3ImGui(t->status.bits.v, t->p2h3, t->p2h3_n);
    }

    void DoFIFO3H2PGui(const Tube *t) {
        this->Header(3, false);

        this->DoStatusImGui(3, false, t->pstatus3, t->hstatus3);

        this->DoFIFO3ImGui(t->status.bits.v, t->h2p3, t->h2p3_n);
    }

    void DoFIFO4P2HGui(const Tube *t) {
        this->Header(4, true);

        this->DoStatusImGui(4, true, t->pstatus4, t->hstatus4);

        this->DoLatchImGui(t->p2h4, t->hstatus4.bits.available);
    }

    void DoFIFO4H2PGui(const Tube *t) {
        this->Header(4, false);

        this->DoStatusImGui(4, false, t->pstatus4, t->hstatus4);

        this->DoLatchImGui(t->h2p4, t->pstatus4.bits.available);
    }

    void DoLatchImGui(uint8_t value, bool available) {
        if (available) {
            this->DoDataImGui("Data", value);
        } else {
            ImGui::Text("Data: *empty*");
        }
    }

    void DoFIFO3ImGui(bool two_bytes, const uint8_t *values, uint8_t n) {
        const char *data1_empty = two_bytes ? "*empty*" : "*N/A*";

        if (n == 0) {
            ImGui::Text("Data 0: *empty*");
            ImGui::Text("Data 1: %s", data1_empty);
        } else if (n == 1) {
            this->DoDataImGui("Data 0", values[0]);
            ImGui::Text("Data 1: %s", data1_empty);
        } else {
            this->DoDataImGui("Data 0", values[0]);
            this->DoDataImGui("Data 1", values[1]);
        }
    }

    void DoDataImGui(const char *prefix, uint8_t value) {
        const std::string *ch = GetByteStringEscaped(value);

        ImGui::Text("%s: %3d %3uu%s (%s%02x) (%s%s)", prefix, (int8_t)value, value, ch->c_str(), g_hex, value, g_bin, BINARY_BYTE_STRINGS[value]);
    }

    void Header(int fifo, bool parasite) {
        char str[100];
        snprintf(str, sizeof str, "FIFO %d %s->%s", fifo, this->GetName(parasite), this->GetName(!parasite));
        ImGuiHeader(str);
    }

    const char *GetName(bool parasite) const {
        return parasite ? "Parasite" : "Host";
    }

    void DoStatusImGui(int fifo, bool parasite, TubeFIFOStatus pstatus, TubeFIFOStatus hstatus) {
        bool not_full, available;
        if (parasite) {
            not_full = pstatus.bits.not_full;
            available = hstatus.bits.available;
        } else {
            not_full = hstatus.bits.not_full;
            available = pstatus.bits.available;
        }

        const char *here = this->GetName(parasite), *there = this->GetName(!parasite);
        ImGui::BulletText("FIFO %d %s->%s Full: %s", fifo, here, there, BOOL_STR(!not_full));
        ImGui::BulletText("FIFO %d %s->%s Data: %s", fifo, here, there, BOOL_STR(available));
    }
};

std::unique_ptr<SettingsUI> CreateTubeDebugWindow(BeebWindow *beeb_window) {
    return CreateDebugUI<TubeDebugWindow>(beeb_window);
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

static void DoBeebStateAnalogueValuesGui(const std::shared_ptr<const BBCMicroReadOnlyState> &beeb_state) {
    ImGuiHeader("\"Analogue\" values");
    for (int ch = 0; ch < 4; ++ch) {
        uint16_t avalue = beeb_state->analogue_channel_values[ch];
        ImGui::BulletText("%d: %-4u %s%03x %.5f", ch, avalue, g_hex, avalue, avalue / 65535.);
    }
}

class ADCDebugWindow : public DebugUI {
  public:
  protected:
    void DoImGui2() override {
        const ADC *adc = m_beeb_state->DebugGetADC();
        const Plus1 *plus1 = m_beeb_state->DebugGetPlus1();
        if (!adc && !plus1) {
            ImGui::Text("No ADC ");
            return;
        }

        if (adc) {
            ImGui::Text("ADC address: %s%04x", g_hex, m_beeb_state->type->adc_addr);
        }

        DoBeebStateAnalogueValuesGui(m_beeb_state);

        if (adc) {
            ImGuiHeader("Status");
            ImGui::Text("Status: %3u %s%02x %s%s", adc->m_status.value, g_hex, adc->m_status.value, g_bin, BINARY_BYTE_STRINGS[adc->m_status.value]);
            ImGui::Text("Conversion time left: %d " MICROSECONDS_UTF8, adc->m_timer);
            ImGui::BulletText("Sampled value: %u", adc->m_avalue);
            ImGui::BulletText("Channel: %u", adc->m_status.bits.channel);
            ImGui::BulletText("Flag: %u", adc->m_status.bits.flag);
            ImGui::BulletText("Precision: %d bits", adc->m_status.bits.prec_10_bit ? 10 : 8);
            ImGui::BulletText("MSB: %u", adc->m_status.bits.msb);
            ImGui::BulletText("Busy: %s", BOOL_STR(!adc->m_status.bits.not_busy));
            ImGui::BulletText("EOC: %s", BOOL_STR(!adc->m_status.bits.not_eoc));
        }

        if (plus1) {
            ImGuiHeader("Status");
            Plus1Status status = plus1->GetStatus();
            ImGui::BulletText("Busy: %s", BOOL_STR(status.bits.adc_busy));
        }
    }

  private:
};

std::unique_ptr<SettingsUI> CreateADCDebugWindow(BeebWindow *beeb_window) {
    return CreateDebugUI<ADCDebugWindow>(beeb_window, ImVec2(225, 315));
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

class DigitalJoystickDebugWindow : public DebugUI {
  public:
  protected:
    void DoImGui2() override {
        int adji_dip = m_beeb_state->DebugGetADJIDIPSwitches();
        if (adji_dip >= 0) {
            ImGuiHeader("Retro Hardware ADJI cartridge");
            ImGui::Text("Address: %s%04x", g_hex, BBCMicro::ADJI_ADDRESSES[adji_dip & 3]);
            this->State();
        } else if (m_beeb_state->type->type_id == BBCMicroTypeID_MasterCompact) {
            ImGuiHeader("Master Compact digital joystick");
            this->State();
        } else {
            ImGui::Text("No digital joystick");
        }
    }

  private:
    void Checkbox(const char *label, bool value) {
        ImGui::Checkbox(label, &value);
    }

    void State() {
        BBCMicroState::DigitalJoystickInputBits bits = m_beeb_state->digital_joystick_state.bits;

        this->Checkbox("Up", bits.up);
        this->Checkbox("Down", bits.down);
        this->Checkbox("Left", bits.left);
        this->Checkbox("Right", bits.right);
        this->Checkbox("Fire 1", bits.fire0);
        this->Checkbox("Fire 2", bits.fire1);
    }
};

std::unique_ptr<SettingsUI> CreateDigitalJoystickDebugWindow(BeebWindow *beeb_window) {
    return CreateDebugUI<DigitalJoystickDebugWindow>(beeb_window, ImVec2(250, 200));
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

class KeyboardDebugWindow : public DebugUI {
  public:
  protected:
    void DoImGui2() override {
        if (IsBBCMicro(m_beeb_state->type->type_id)) {
            ImGuiHeader("Keyboard State");
            ImGui::Text("Auto scan: %s", BOOL_STR(m_beeb_state->addressable_latch.bits.not_kb_write));
            ImGui::Text("Auto scan column: %u (0x%x)", m_beeb_state->key_scan_column, m_beeb_state->key_scan_column);
        }

        ImGuiHeader("Keyboard Matrix");

        ImGui::TextUnformatted("   | 0 1 2 3 4 5 6 7 8 9 A B C D E F");
        ImGui::TextUnformatted("---+--------------------------------");

        char text[100];
        for (uint8_t row = 0, num_rows = m_beeb_state->type->num_keyboard_rows; row < num_rows; ++row) {
            char *p = text;
            *p++ = (char)('0' + row);
            *p++ = '_';
            *p++ = ' ';
            *p++ = '|';

            for (uint8_t col = 0; col < 16; ++col) {
                *p++ = ' ';
                *p++ = m_beeb_state->key_columns[col] & 1 << row ? '*' : '.';
            }
            *p++ = 0;
            ImGui::TextUnformatted(text);
        }

        ImGuiHeader("Keys Pressed");
        BBCMicroType::GetKeyNameFn get_key_name_fn = m_beeb_state->type->get_key_name_fn;
        bool any = false;
        for (uint8_t row = 1; row < 8; ++row) {
            for (uint8_t col = 0; col < 16; ++col) {
                if (m_beeb_state->key_columns[col] & 1 << row) {
                    uint8_t code = row << 4 | col;
                    ASSERT(!(code & 0x80));
                    ImGui::BulletText("%s%02x: %s", g_hex, code, (*get_key_name_fn)((int8_t)code));
                    any = true;
                }
            }
        }
        if (!any) {
            ImGui::TextUnformatted("(None)");
        }
    }

  private:
};

std::unique_ptr<SettingsUI> CreateKeyboardDebugWindow(BeebWindow *beeb_window) {
    return CreateDebugUI<KeyboardDebugWindow>(beeb_window, ImVec2(280, 450));
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

class MouseDebugWindow : public DebugUI {
  public:
  protected:
    void DoImGui2() override {
        if (!m_beeb_thread->HasMouse()) {
            ImGui::TextUnformatted("Mouse not enabled");
        } else {
            uint8_t buttons = m_beeb_state->DebugGetMouseButtons();

            ImGuiHeader("Mouse State");
            {
                ImGuiIDPusher pusher(1);

                ImGuiCheckboxFlags("Left", &buttons, BBCMicroMouseButton_Left);
                ImGuiCheckboxFlags("Middle", &buttons, BBCMicroMouseButton_Middle);
                ImGuiCheckboxFlags("Right", &buttons, BBCMicroMouseButton_Right);

                ImGui::Text("X Delta: %d", m_beeb_state->mouse_dx);
                ImGui::Text("Y Delta: %d", m_beeb_state->mouse_dy);
            }

            ImGuiHeader("Debug Mouse \"Control\"");
            {
                ImGuiIDPusher pusher(2);

                this->MouseMotion("Left", -1, 0);
                this->MouseMotion("Right", 1, 0);
                this->MouseMotion("Up", 0, -1);
                this->MouseMotion("Down", 0, 1);
            }
        }
    }

  private:
    void MouseMotion(const char *name, int dx, int dy) {
        if (ImGui::ButtonEx(name, ImVec2(0, 0), ImGuiItemFlags_ButtonRepeat)) {
            m_beeb_thread->Send(std::make_shared<BeebThread::MouseMotionMessage>(dx, dy));
        }
    }
};

std::unique_ptr<SettingsUI> CreateMouseDebugWindow(BeebWindow *beeb_window) {
    return CreateDebugUI<MouseDebugWindow>(beeb_window, ImVec2(200, 300));
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

class WD1770DebugWindow : public DebugUI {
  public:
  protected:
    void DoImGui2() override {
        if (!m_beeb_state->disc_interface) {
            ImGui::TextUnformatted("No disk interface");
            return;
        }

        const WD1770 *fdc;
        DiscInterfaceControl control;
        if (!m_beeb_state->DebugGetWD1770(&fdc, &control)) {
            ImGui::Text("Not 1770 interface: %s", m_beeb_state->disc_interface->display_name.c_str());
            return;
        }

        ImGui::Text("Disk interface: %s", m_beeb_state->disc_interface->display_name.c_str());
        ImGui::Text("FDC type: %s", fdc->m_is1772 ? "1772" : "1770");
        //if (ImGui::CollapsingHeader("Register Values")) {
        //    Register("Status ", fdc->m_status.value);
        //    Register("Command", fdc->m_command.value);
        //    Register("Track  ", fdc->m_track);
        //    Register("Sector ", fdc->m_sector);
        //    Register("Data   ", fdc->m_data);

        //    ImGui::Separator();
        //}

        bool type1 = !(fdc->m_command.value & 0x80);

        Register("Track  ", fdc->m_track);
        Register("Sector ", fdc->m_sector);
        Register("Data   ", fdc->m_data);

        ImGuiHeader("Status Register");
        Register("Status ", fdc->m_status.value);
        ImGui::BulletText("Motor On: %d", fdc->m_status.bits.motor_on);
        ImGui::BulletText("Write Protect: %d", fdc->m_status.bits.write_protect);
        ImGui::BulletText("%s: %d", type1 ? "Spin-up" : "Record Type", fdc->m_status.bits.deleted_or_spinup);
        ImGui::BulletText("Record Not Found: %d", fdc->m_status.bits.rnf);
        ImGui::BulletText("CRC Error: %d", fdc->m_status.bits.crc_error);
        ImGui::BulletText("%s: %d", type1 ? "Track 00" : "Lost Data", fdc->m_status.bits.lost_or_track0);
        ImGui::BulletText("%s: %d", type1 ? "Index" : "Data Request", fdc->m_status.bits.drq_or_idx);
        ImGui::BulletText("Busy: %d", fdc->m_status.bits.busy);

        ImGuiHeader("Command");
        Register("Command", fdc->m_command.value);
        if (type1) {
            bool step = false;
            const char *name;
            if ((fdc->m_command.value & 0xe0) == 0) {
                name = fdc->m_command.value & 0x10 ? "Seek" : "Restore";
                step = false;
            } else {
                static const char *NAMES[] = {nullptr, "Step", "Step In", "Step Out"};
                name = NAMES[fdc->m_command.bits_step.cmd];
                ASSERT(name);
                step = true;
            }

            CommandName(name);
            if (step) {
                ImGui::BulletText("Update Track Register: %s", BOOL_STR(fdc->m_command.bits_step.u));
            }

            HBit(fdc->m_command.bits_i.h);
            ImGui::BulletText("Verify: %u", fdc->m_command.bits_i.v);

            const uint8_t *step_rates = fdc->m_is1772 ? WD1770::STEP_RATES_MS_1772 : WD1770::STEP_RATES_MS_1770;
            ImGui::BulletText("Step Rate: %u ms", step_rates[fdc->m_command.bits_i.r]);
        } else if ((fdc->m_command.value & 0xc0) == 0x80) {
            // Type II
            ImGui::BulletText("Command: %s", fdc->m_command.value & 0x20 ? "Write Sector" : "Read Sector");
            ImGui::BulletText("Multiple Sectors: %s", BOOL_STR(fdc->m_command.bits_ii.m));
            HBit(fdc->m_command.bits_ii.h);
            EBit(fdc->m_command.bits_ii.e);
            PBit(fdc->m_command.bits_ii.p);
            ImGui::BulletText("Write Deleted Data: %s", BOOL_STR(fdc->m_command.bits_ii.a0));
        } else if ((fdc->m_command.value & 0xf0) == 0xd0) {
            // Type IV
            ImGui::BulletText("Command: Reset");
            ImGui::BulletText("Index Pulse: %s", BOOL_STR(fdc->m_command.bits_iv.index));
            ImGui::BulletText("Immediate: %s", BOOL_STR(fdc->m_command.bits_iv.immediate));
            ImGui::BulletText("No Interrupt: %s", BOOL_STR((fdc->m_command.value & 0x0f) == 0x00));
        } else {
            // Type III
            ImGui::BulletText("Command: %s", fdc->m_command.value & 0x10 ? "Write Track" : "Read Track");
            HBit(fdc->m_command.bits_iii.h);
            EBit(fdc->m_command.bits_iii.e);
            PBit(fdc->m_command.bits_iii.p);
        }

        ImGuiHeader("Control");
        ImGui::BulletText("Drive: %d", control.drive);
        ImGui::BulletText("Density: %s", control.dden ? "Double" : "Single");
        ImGui::BulletText("Side: %d", control.side);
        ImGui::BulletText("Reset: %d", control.reset);
    }

  private:
    static void PBit(uint8_t p) {
        ImGui::BulletText("Write Precompensation: %s", BOOL_STR(p));
    }
    static void EBit(uint8_t e) {
        ImGui::BulletText("Settling Delay: %s", BOOL_STR(e));
    }

    static void HBit(uint8_t h) {
        ImGui::BulletText("Spin Up: %s", BOOL_STR(!h));
    }

    static void CommandName(const char *name) {
        // I think the null case is actually unreachable, but gcc
        // moans about it and who am I to argue.
        ImGui::BulletText("Command: %s", name ? name : "");
    }

    static void Register(const char *name, uint8_t value) {
        ImGui::Text("%s: %s%02x %-3d %s%s", name, g_hex, value, value, g_bin, BINARY_BYTE_STRINGS[value]);
    }
};

std::unique_ptr<SettingsUI> CreateWD1770DebugWindow(BeebWindow *beeb_window) {
    return CreateDebugUI<WD1770DebugWindow>(beeb_window, ImVec2(300, 300));
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

class DiskDriveDebugWindow : public DebugUI {
  public:
    void DoImGui2() override {
        if (!m_beeb_state->disc_interface) {
            ImGui::TextUnformatted("No disk interface");
            return;
        }

        for (int drive = 0; drive < NUM_DRIVES; ++drive) {
            char text[100];
            snprintf(text, sizeof text, "Drive %d", drive);
            ImGuiHeader(text);

            if (const BBCMicroState::DiscDrive *dd = m_beeb_state->DebugGetDrive(drive)) {
                ImGui::BulletText("Motor: %s", dd->motor ? "on" : "off");
                ImGui::BulletText("Track: %u", dd->track);
                ImGui::BulletText("Drive write protect: %s", dd->is_write_protected ? "yes" : "no");
                if (!!dd->disc_image) {
                    DiscImageSummary image = dd->disc_image->GetSummary();
                    ImGui::BulletText("Disc name: %s", image.name.c_str());
                    ImGui::BulletText("Disc load method: %s", image.load_method.c_str());
                    ImGui::BulletText("Disc description: %s", image.description.c_str());
                    ImGui::BulletText("Disc hash: %s", image.hash.c_str());
                    ImGui::BulletText("Disc write protect: %s", dd->disc_image->IsWriteProtected() ? "yes" : "no");
                } else {
                    ImGui::Text("(No disc present)");
                }

                ImGui::BulletText("Seek sound: %s (%u)", GetDiscDriveSoundEnumName(dd->seek_sound), dd->seek_sound);
                ImGui::BulletText("Spin sound: %s (%u)", GetDiscDriveSoundEnumName(dd->spin_sound), dd->spin_sound);
            } else {
                ImGui::Text("(Not present)");
            }
        }
    }

  protected:
  private:
};

std::unique_ptr<SettingsUI> CreateDiskDriveDebugWindow(BeebWindow *beeb_window) {
    return CreateDebugUI<DiskDriveDebugWindow>(beeb_window, ImVec2(300, 300));
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

class HardDiskDebugWindow : public DebugUI {
  public:
    void DoImGui2() override {
        const HardDiskImageSet *hds = m_beeb_state->DebugGetHardDiskImageSet();
        if (!hds) {
            ImGui::TextUnformatted("No hard disk interface");
            return;
        }

        for (int i = 0; i < NUM_HARD_DISKS; ++i) {
            char text[100];
            snprintf(text, sizeof text, "SCSI LUN %d", i);
            ImGuiHeader(text);

            if (!hds->images[i]) {
                ImGui::TextUnformatted("(Not connected)");
            } else {
                ImGui::BulletText("File name: %s", hds->images[i]->dat_path.c_str());

                HardDiskGeometry g = hds->images[i]->GetGeometry();

                ImGui::BulletText("Heads: %u", g.num_heads);
                ImGui::BulletText("Cylinders: %u", g.num_cylinders);

                // TODO - the 33 needs to go somewhere better than this...!
                uint32_t max_lba = g.num_heads * g.num_cylinders * 33u;
                ImGui::BulletText("Approx max LBA: %" PRIu32 " (0x%" PRIx32 ")", max_lba, max_lba);
            }
        }
    }

  protected:
  private:
};

std::unique_ptr<SettingsUI> CreateHardDiskDebugWindow(BeebWindow *beeb_window) {
    return CreateDebugUI<HardDiskDebugWindow>(beeb_window, ImVec2(300, 300));
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

class SCSIDebugWindow : public DebugUI {
  public:
    void DoImGui2() override {
        const SCSI *scsi = m_beeb_state->DebugGetSCSI();
        if (!scsi) {
            ImGui::TextUnformatted("No SCSI interface");
            return;
        }

        ImGui::Text("Phase: %s", GetSCSIPhaseEnumName(scsi->m_phase));
        ImGui::Text("Next: %" PRIu32 " (0x%" PRIx32 ")", scsi->m_next, scsi->m_next);
        ImGuiHeader("Status register");
        ImGuiByteValue("Value", scsi->m_status_register.value);
        ImGui::Text("msg=%d bsy=%d irq=%d req=%d io=%d cd=%d",
                    scsi->m_status_register.bits.msg,
                    scsi->m_status_register.bits.bsy,
                    scsi->m_status_register.bits.irq,
                    scsi->m_status_register.bits.req,
                    scsi->m_status_register.bits.io,
                    scsi->m_status_register.bits.cd);
        ImGuiHeader("Command");
        ImGuiByteValue(GetSCSICommandEnumName(scsi->m_cmd[0]), scsi->m_cmd[0]);
        for (size_t i = 1; i < sizeof scsi->m_cmd; ++i) {
            char text[100];
            snprintf(text, sizeof text, "+%zu", i);
            ImGuiByteValue(text, scsi->m_cmd[i]);
        }
    }

  protected:
  private:
};

std::unique_ptr<SettingsUI> CreateSCSIDebugWindow(BeebWindow *beeb_window) {
    return CreateDebugUI<SCSIDebugWindow>(beeb_window, ImVec2(300, 300));
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

class SerialDebugWindow : public DebugUI {
  public:
    void DoImGui2() override {
        const SERPROC *serproc;
        const MC6850 *mc6850;
        if (!m_beeb_state->DebugGetSerial(&serproc, &mc6850)) {
            ImGui::TextUnformatted("No serial hardware");
            return;
        }

        ImGuiHeader("SERPROC");
        ImGuiByteValue("SERPROC control", serproc->m_control.value);
        ImGui::BulletText("Tx baud: %u", SERPROC_BAUD_RATES[serproc->m_control.bits.tx_baud]);
        ImGui::BulletText("Rx baud: %u", SERPROC_BAUD_RATES[serproc->m_control.bits.rx_baud]);
        ImGui::BulletText("Mode: %s", serproc->m_control.bits.rs423 ? "RS423" : "Tape");
        ImGui::BulletText("Tape motor: %s", BOOL_STR_ON_OFF(serproc->m_control.bits.motor));

        ImGuiHeader("ACIA Control");
        ImGuiByteValue("ACIA Control", mc6850->m_control.value);
        ImGui::BulletText("Counter divide: %s", GetMC6850CounterDivideSelectEnumName(mc6850->m_control.bits.counter_divide_select));
        ImGui::BulletText("(Effective tx baud rate: ~%d)", this->GetEffectiveBaudRate(mc6850->m_control.bits.counter_divide_select, serproc->m_control.bits.tx_baud));
        ImGui::BulletText("(Effective rx baud rate: ~%d)", this->GetEffectiveBaudRate(mc6850->m_control.bits.counter_divide_select, serproc->m_control.bits.rx_baud));
        ImGui::BulletText("Word: %s", GetMC6850WordSelectEnumName(mc6850->m_control.bits.word_select));
        ImGui::BulletText("Tx Control: %s", GetMC6850TransmitterControlEnumName(mc6850->m_control.bits.transmitter_control));
        ImGui::BulletText("Rx IRQ enable: %s", BOOL_STR_ON_OFF(mc6850->m_control.bits.rx_irq_en));

        ImGuiHeader("ACIA Status");
        MC6850::StatusRegister status = mc6850->GetStatusRegister();
        ImGuiByteValue("ACIA Status", status.value);
        ImGui::BulletText("Rx Data Reg Full: %u", status.bits.rdrf);
        ImGui::BulletText("Tx Data Reg Empty: %u", status.bits.tdre);
        ImGui::BulletText("Not DCD: %u (DCD: %u)", status.bits.not_dcd, !status.bits.not_dcd);
        ImGui::BulletText("Not CTS: %u (CTS: %u)", status.bits.not_cts, !status.bits.not_cts);
        ImGui::BulletText("Framing Error: %u", status.bits.fe);
        ImGui::BulletText("Receiver Overrun: %u", status.bits.ovrn);
        ImGui::BulletText("Parity Error: %u", status.bits.pe);
        ImGui::BulletText("IRQ: %u", status.bits.irq);
    }

  protected:
  private:
    unsigned GetEffectiveBaudRate(MC6850CounterDivideSelect divide_select, SERPROCBaudRate serproc_baud) const {
        unsigned scale;
        switch (divide_select) {
        case MC6850CounterDivideSelect_1:
            scale = 64;
            break;

        case MC6850CounterDivideSelect_16:
            scale = 4;
            break;

        case MC6850CounterDivideSelect_64:
            scale = 1;
            break;

        default:
            return 0;
        }

        ASSERT(serproc_baud < 8);
        return SERPROC_BAUD_RATES[serproc_baud] * scale;
    }
};

std::unique_ptr<SettingsUI> CreateSerialDebugWindow(BeebWindow *beeb_window) {
    return CreateDebugUI<SerialDebugWindow>(beeb_window, ImVec2(300, 300));
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

void ImGuiSymbolGroupEnabledCheckbox(SymbolTable *symbol_table, const SymbolGroup *group, bool show_label) {
    std::string label;

    if (show_label) {
        label = std::to_string(group->index);
        if (!group->name.empty()) {
            label += ". " + group->name;
        }
    }

    ImGuiIDPusher id_pusher(group->index);

    ImGuiItemFlagPusher flag_pusher;

    if (group->state == SymbolGroupState_Indeterminate) {
        flag_pusher.Push(ImGuiItemFlags_MixedValue, true);
    }

    bool enabled = group->state == SymbolGroupState_Enabled;
    if (ImGui::Checkbox(label.c_str(), &enabled)) {
        symbol_table->EnableFilesInGroup(group->index, enabled);
    }
}

static std::string GetDisplayTextForFileAddressSuffixes(const std::vector<std::string> &address_suffixes) {
    std::string display_text;
    for (const std::string &address_suffix : address_suffixes) {
        if (!display_text.empty()) {
            display_text += ";";
        }
        display_text += address_suffix;
    }

    return display_text;
}

template <class T>
static bool ImGuiEnumStateSelectable(T *ptr, T value) {
    if (ImGui::Selectable(GetEnumName(value), *ptr == value)) {
        *ptr = value;
        return true;
    } else {
        return false;
    }
}

static const char ADDRESS_SUFFIXES_POPUP[] = "address_suffixes_popup";

class SymbolGroupManagementUI : public SettingsUI {
    // Group Management Window dimensions
    static constexpr float MANAGEMENT_TABLE_RESERVED_HEIGHT = 100.0f; // Space for buttons below table

    // Context Edit Modal dimensions
    static constexpr float CONTEXT_MODAL_WIDTH = 600.0f;
    static constexpr float CONTEXT_MODAL_HEIGHT = 400.0f;

    // Table column widths
    static constexpr float COL_INDEX_WIDTH = 20.0f;
    static constexpr float COL_SELECT_WIDTH = 15.0f;
    static constexpr float COL_MOVE_WIDTH = 60.0f;
    static constexpr float COL_ENABLED_WIDTH = 80.0f;
    static constexpr float COL_GROUP_NAME_WIDTH = 120.0f;
    static constexpr float COL_COUNT_WIDTH = 40.0f;
    static constexpr float COL_CONTEXTS_WIDTH = 100.0f;
    static constexpr float COL_SOURCE_FILE_WIDTH = 220.0f;

    // UI Layout constants
    static constexpr int MAX_GROUP_NAME_LENGTH = 255;

    // Help text sizing
    static constexpr float CONTEXT_HELP_LINES = 11.0f; // Number of lines in context help

    // Button spacing
    static constexpr float ARROW_BUTTON_SPACING = 2.0f;

  public:
    explicit SymbolGroupManagementUI(BeebWindow *beeb_window)
        : m_beeb_window(beeb_window) {
        this->SetDefaultSize(ImVec2(750.0f, 500.f));
    }

    void DoImGui() override {
        //ImGui::Text("Manage Symbol Groups and Precedence");
        //ImGui::Separator();

        // Get reference to groups
        SymbolTable &symbol_table = *m_beeb_window->GetMutableSymbolTable();
        //const auto &groups = symbol_table.GetAllGroups();
        const size_t num_files = symbol_table.GetNumFiles();

        // Ensure selection state matches group count
        if (m_selected_files.size() != num_files) {
            m_selected_files.resize(num_files, false);
        }

        ImGuiHeader("Symbol Files");

        if (num_files == 0) {
            ImGui::Text("No symbol groups loaded.");
        } else {
            ImGui::Text("Files are ordered by precedence (lower position = higher precedence)");

            // Show total symbol counts
            size_t enabled_count = symbol_table.GetEnabledSymbolCount();
            size_t total_count = symbol_table.GetSymbolCount();
            if (enabled_count == total_count) {
                ImGui::Text("Total symbols: %zu", enabled_count);
            } else {
                ImGui::Text("Active symbols: %zu / %zu", enabled_count, total_count);
            }

            ImGui::Separator();

            // Count selected groups
            size_t selected_count = 0;
            for (size_t i = 0; i < m_selected_files.size(); ++i) {
                if (m_selected_files[i]) {
                    selected_count++;
                }
            }

            // Table setup
            ImGuiTableFlags table_flags = ImGuiTableFlags_BordersOuter | ImGuiTableFlags_BordersV |
                                          ImGuiTableFlags_RowBg | ImGuiTableFlags_Resizable;

            // Calculate table height to fit content without excessive scrolling
            float table_height = ImGui::GetTextLineHeightWithSpacing() * (num_files + 1);                               // +1 for header
            table_height = std::min(table_height, ImGui::GetContentRegionAvail().y - MANAGEMENT_TABLE_RESERVED_HEIGHT); // Reserve space for buttons below

            if (ImGui::BeginTable("symbol_files", 8, table_flags)) {
                // Reordered columns: # first, then Select, then Move
                ImGui::TableSetupColumn("#", ImGuiTableColumnFlags_WidthFixed, COL_INDEX_WIDTH);
                ImGui::TableSetupColumn("", ImGuiTableColumnFlags_WidthFixed, COL_SELECT_WIDTH);
                ImGui::TableSetupColumn("Move", ImGuiTableColumnFlags_WidthFixed, COL_MOVE_WIDTH);
                ImGui::TableSetupColumn("Enabled", ImGuiTableColumnFlags_WidthFixed, COL_ENABLED_WIDTH);
                ImGui::TableSetupColumn("Group", ImGuiTableColumnFlags_WidthStretch, COL_GROUP_NAME_WIDTH);
                ImGui::TableSetupColumn("Count", ImGuiTableColumnFlags_WidthFixed, COL_COUNT_WIDTH);
                ImGui::TableSetupColumn("Suffixes", ImGuiTableColumnFlags_WidthStretch, COL_CONTEXTS_WIDTH);
                ImGui::TableSetupColumn("Source File", ImGuiTableColumnFlags_WidthStretch, COL_SOURCE_FILE_WIDTH);

                // Show headers
                ImGui::TableHeadersRow();

                // List all groups
                for (size_t file_index = 0; file_index < num_files; ++file_index) {
                    const SymbolFile *file = symbol_table.GetFileByIndex(file_index);

                    ImGuiIDPusher id_pusher((int)file_index);

                    ImGui::TableNextRow();

                    // Row selection state
                    bool is_selected = file_index < m_selected_files.size() && m_selected_files[file_index];

                    // Apply subtle background color for selected items (not hover highlighting)
                    if (is_selected) {
                        ImGui::TableSetBgColor(ImGuiTableBgTarget_RowBg1, IM_COL32(70, 140, 200, 40));
                    }

                    // Column 0: Order number with row-spanning selectable for hover highlighting (ImGui demo style)
                    ImGui::TableSetColumnIndex(0);
                    char row_label[32];
                    snprintf(row_label, sizeof row_label, "%zu", file_index);

                    // Use visible Selectable with text content
                    ImGuiSelectableFlags selectable_flags = ImGuiSelectableFlags_SpanAllColumns | ImGuiSelectableFlags_AllowOverlap;
                    ImGui::Selectable(row_label, false, selectable_flags, ImVec2(0, ImGui::GetFrameHeight()));

                    // Store column positions for double-click detection (contexts only)
                    static float contexts_col_start = 0;
                    static float contexts_col_end = 0;

                    // Handle double-click on row for context editing
                    if (ImGui::IsItemHovered() && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
                        ImVec2 mouse_pos = ImGui::GetMousePos();

                        // Check if double-click was in Contexts column
                        if (mouse_pos.x >= contexts_col_start && mouse_pos.x < contexts_col_end) {
                            ImGui::OpenPopup(ADDRESS_SUFFIXES_POPUP);
                        }
                    }

                    // Column 1: Selection checkbox - centered
                    ImGui::TableSetColumnIndex(1);
                    // Center the checkbox in the column
                    float column_width = ImGui::GetColumnWidth();
                    float checkbox_width = ImGui::GetFrameHeight(); // Checkbox is square
                    float center_offset = (column_width - checkbox_width) * 0.5f;
                    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + center_offset);

                    bool selected = is_selected;
                    if (ImGui::Checkbox("##select", &selected)) {
                        m_selected_files[file_index] = selected;
                    }

                    // Column 2: Move buttons
                    ImGui::TableSetColumnIndex(2);
                    // Up button
                    if (file_index > 0) { // Can't move above first position
                        if (ImGui::ArrowButton("##up", ImGuiDir_Up)) {
                            if (symbol_table.MoveFile(file_index, file_index - 1)) {
                                // Swap selection states too
                                if (file_index < m_selected_files.size() && file_index - 1 < m_selected_files.size()) {
                                    bool temp = m_selected_files[file_index];
                                    m_selected_files[file_index] = m_selected_files[file_index - 1];
                                    m_selected_files[file_index - 1] = temp;
                                }
                            }
                        }
                    } else {
                        ImGui::Dummy(ImVec2(ImGui::GetFrameHeight(), ImGui::GetFrameHeight()));
                    }

                    ImGui::SameLine(0, 2); // Tight spacing

                    // Down button
                    if (file_index < num_files - 1) { // Can't move below last position
                        if (ImGui::ArrowButton("##down", ImGuiDir_Down)) {
                            if (symbol_table.MoveFile(file_index, file_index + 1)) {
                                // Swap selection states too
                                if (file_index < m_selected_files.size() && file_index + 1 < m_selected_files.size()) {
                                    bool temp = m_selected_files[file_index];
                                    m_selected_files[file_index] = m_selected_files[file_index + 1];
                                    m_selected_files[file_index + 1] = temp;
                                }
                            }
                        }
                    } else {
                        ImGui::Dummy(ImVec2(ImGui::GetFrameHeight(), ImGui::GetFrameHeight()));
                    }

                    // Column 3: Enabled checkbox - centered
                    ImGui::TableSetColumnIndex(3);
                    CentreCheckboxInColumn();

                    bool enabled = file->enabled;
                    if (ImGui::Checkbox("##enabled", &enabled)) {
                        symbol_table.EnableFile(file_index, enabled);
                    }

                    // Column 4: Group name (always editable input field)
                    ImGui::TableSetColumnIndex(4);
                    {
                        // Make InputText fill the column width
                        ImGui::SetNextItemWidth(ImGui::GetColumnWidth());

                        int group_index = file->group_index;
                        if (ImGui::InputInt("##group", &group_index, 0)) {
                            if (ImGui::IsItemDeactivatedAfterEdit()) {
                                if (group_index >= 0 && (unsigned)group_index < MAX_NUM_SYMBOL_FILE_GROUPS) {
                                    symbol_table.SetFileGroupIndex(file_index, (uint8_t)group_index);
                                }
                            }
                        }
                    }

                    // Column 5: Symbol count for this file
                    ImGui::TableSetColumnIndex(5);
                    size_t group_symbol_count = symbol_table.GetSymbolCountForFile(file_index);
                    ImGui::Text("%zu", group_symbol_count);
                    if (ImGui::IsItemHovered()) {
                        ImGui::BeginTooltip();
                        ImGui::Text("Number of symbols in this group");
                        if (group_symbol_count > 0) {
                            if (file->enabled) {
                                ImGui::Text("All %zu symbols are active", group_symbol_count);
                            } else {
                                ImGui::Text("All %zu symbols are disabled", group_symbol_count);
                            }
                        }
                        ImGui::EndTooltip();
                    }

                    // Column 6: Contexts (with double-click editing)
                    ImGui::TableSetColumnIndex(6);

                    // Store column position for double-click detection
                    contexts_col_start = ImGui::GetCursorScreenPos().x;
                    contexts_col_end = contexts_col_start + ImGui::GetColumnWidth();

                    // Display contexts (clickable) - show all contexts, no truncation
                    std::string display_text = GetDisplayTextForFileAddressSuffixes(file->address_suffixes);
                    if (!file->address_suffixes.empty()) {
                        display_text += std::string(" (") + GetSymbolFileAddressSuffixModeEnumName(file->address_suffix_mode) + ")";
                    }

                    ImGui::TextUnformatted(display_text.c_str());

                    if (ImGui::IsItemHovered()) {
                        ImGui::BeginTooltip();
                        ImGui::Text("Double-click to edit");
                        ImGui::EndTooltip();
                    }

                    // Column 7: Source file
                    ImGui::TableSetColumnIndex(7);
                    if (file->file_path.empty()) {
                        ImGui::Text("-");
                    } else {
                        // Show just filename
                        std::string filename = file->file_path;
                        size_t slash_pos = filename.find_last_of("/\\");
                        if (slash_pos != std::string::npos) {
                            filename = filename.substr(slash_pos + 1);
                        }
                        ImGui::Text("%s", filename.c_str());

                        if (ImGui::IsItemHovered()) {
                            ImGui::BeginTooltip();
                            ImGui::Text("Full path: %s", file->file_path.c_str());
                            ImGui::EndTooltip();
                        }
                    }

                    if (ImGui::BeginPopup(ADDRESS_SUFFIXES_POPUP)) {
                        if (ImGui::BeginCombo("Suffix Mode", GetSymbolFileAddressSuffixModeEnumName(file->address_suffix_mode))) {
                            SymbolFileAddressSuffixMode address_suffix_mode = file->address_suffix_mode;

                            ImGuiEnumStateSelectable(&address_suffix_mode, SymbolFileAddressSuffixMode_Exclusive);
                            ImGuiEnumStateSelectable(&address_suffix_mode, SymbolFileAddressSuffixMode_Inclusive);

                            ImGui::EndCombo();

                            if (address_suffix_mode != file->address_suffix_mode) {
                                symbol_table.SetFileAddressSuffixMode(file_index, address_suffix_mode);
                            }
                        }
                        ImGui::Separator();

                        if (ImGui::InputText("Suffix", m_address_suffix_buffer, sizeof m_address_suffix_buffer, ImGuiInputTextFlags_EnterReturnsTrue)) {
                            m_address_suffix_error.clear();

                            for (const char *c = m_address_suffix_buffer; *c != 0; ++c) {
                                if (!isalnum(*c)) {
                                    // cheeky way of avoiding running into any UTF-8...
                                    m_address_suffix_error = "Suffix must be alphanumeric only";
                                    break;
                                } else if (!IsValidAddressSuffixChar(*c)) {
                                    m_address_suffix_error = "Invalid address suffix char: '" + std::string(1, *c) + "'";
                                    break;
                                }
                            }

                            if (m_address_suffix_error.empty()) {
                                std::vector<std::string> address_suffixes = file->address_suffixes;

                                address_suffixes.push_back(m_address_suffix_buffer);

                                symbol_table.SetFileAddressSuffixes(file_index, std::move(address_suffixes));
                            }
                        }

                        if (!m_address_suffix_error.empty()) {
                            ImGuiStyleColourPusher pusher(ImGuiCol_Text, ImVec4(1.0f, 0.3f, 0.3f, 1.0f));
                            ImGui::TextUnformatted(m_address_suffix_error.c_str());
                        }

                        {
                            size_t erase_index = file->address_suffixes.size();
                            for (size_t i = 0; i < file->address_suffixes.size(); ++i) {
                                ImGuiIDPusher pusher((void *)i);

                                if (ImGui::Button("x")) {
                                    erase_index = i;
                                }

                                ImGui::SameLine();

                                ImGui::TextUnformatted(file->address_suffixes[i].c_str());
                            }

                            if (erase_index < file->address_suffixes.size()) {
                                std::vector<std::string> address_suffixes = file->address_suffixes;

                                address_suffixes.erase(address_suffixes.begin() + (ptrdiff_t)erase_index);

                                symbol_table.SetFileAddressSuffixes(file_index, std::move(address_suffixes));
                            }
                        }

                        ImGui::EndPopup();
                    }
                }

                ImGui::EndTable();
            }

            ImGui::Separator();

            // Action buttons
            if (ImGui::Button("Reload All")) {
                Messages msg(m_beeb_window->GetMessageList());
                symbol_table.ReloadAllFiles(&msg);
                msg.i.f("All symbol files have been reloaded from disk.\n");
            }

            ImGui::SameLine();

            // Multi-delete button
            if (selected_count == 0) {
                ImGui::BeginDisabled();
            }

            if (ImGui::Button("Delete Selected")) {
                // Delete groups from highest index to lowest to maintain indices
                for (int idx = static_cast<int>(m_selected_files.size()) - 1; idx >= 0; --idx) {
                    if (m_selected_files[static_cast<size_t>(idx)]) {
                        symbol_table.RemoveFile(static_cast<size_t>(idx));
                    }
                }
                // Reset selection state
                m_selected_files.clear();
            }

            if (selected_count == 0) {
                ImGui::EndDisabled();
                if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
                    ImGui::SetTooltip("Select one or more groups to delete");
                }
            } else {
                if (ImGui::IsItemHovered()) {
                    ImGui::SetTooltip("Delete %zu selected group%s", selected_count, selected_count > 1 ? "s" : "");
                }
            }

            ImGui::Separator();

            ImGuiHeader("Symbol Groups");

            ImGui::Checkbox("Show used", &m_show_used_groups);

            if (ImGui::BeginTable("symbol_groups", 3, table_flags)) {
                ImGui::TableSetupColumn("#", ImGuiTableColumnFlags_WidthFixed, 50.f);
                ImGui::TableSetupColumn("Enabled", ImGuiTableColumnFlags_WidthFixed, 0.f);
                ImGui::TableSetupColumn("Name", ImGuiTableColumnFlags_WidthStretch, 0.f);

                ImGui::TableHeadersRow();

                for (unsigned group_index = 0; group_index < MAX_NUM_SYMBOL_FILE_GROUPS; ++group_index) {
                    const SymbolGroup *group = symbol_table.GetSymbolGroupByIndex((uint8_t)group_index);

                    if (m_show_used_groups && !group->used) {
                        continue;
                    }

                    ImGui::TableNextRow();

                    ImGuiIDPusher id_pusher(group_index);

                    ImGui::TableSetColumnIndex(0);
                    ImGui::Text("%3u (0x%02x)", group_index, group_index);

                    ImGui::TableSetColumnIndex(1);
                    CentreCheckboxInColumn();
                    ImGuiSymbolGroupEnabledCheckbox(&symbol_table, group, false);

                    ImGui::TableSetColumnIndex(2);
                    ImGui::SetNextItemWidth(ImGui::GetColumnWidth());
                    ImGuiInputText("##group_name", symbol_table.GetGroupMutableName((uint8_t)group_index));
                }

                ImGui::EndTable();
            }
        }
    }

    bool OnClose() override {
        return false; // Don't save config on close
    }

  protected:
  private:
    BeebWindow *m_beeb_window = nullptr;

    // Selection state for group management
    std::vector<bool> m_selected_files;

    char m_address_suffix_buffer[20] = {};
    std::string m_address_suffix_error;

    bool m_show_used_groups = true;

    static void CentreCheckboxInColumn() {
        // Center the checkbox in the column
        float enabled_column_width = ImGui::GetColumnWidth();
        float enabled_checkbox_width = ImGui::GetFrameHeight(); // Checkbox is square
        float enabled_center_offset = (enabled_column_width - enabled_checkbox_width) * 0.5f;
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + enabled_center_offset);
    }
};

std::unique_ptr<SettingsUI> CreateSymbolGroupManagementWindow(BeebWindow *beeb_window) {
    return std::make_unique<SymbolGroupManagementUI>(beeb_window);
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

//// Tables: Sorting & Miscellaneous functions
//// - Sorting: call TableGetSortSpecs() to retrieve latest sort specs for the table. NULL when not sorting.
////   When 'sort_specs->SpecsDirty == true' you should sort your data. It will be true when sorting specs have
////   changed since last call, or the first time. Make sure to set 'SpecsDirty = false' after sorting,
////   else you may wastefully sort your data every frame!
//// - Functions args 'int column_n' treat the default value of -1 as the same as passing the current column index.
//IMGUI_API ImGuiTableSortSpecs*  TableGetSortSpecs();                        // get latest sort specs for the table (NULL if not sorting).  Lifetime: don't hold on this pointer over multiple frames or past any subsequent call to BeginTable().

//// Sorting specifications for a table (often handling sort specs for a single column, occasionally more)
//// Obtained by calling TableGetSortSpecs().
//// When 'SpecsDirty == true' you can sort your data. It will be true with sorting specs have changed since last call, or the first time.
//// Make sure to set 'SpecsDirty = false' after sorting, else you may wastefully sort your data every frame!
//struct ImGuiTableSortSpecs
//{
//    const ImGuiTableColumnSortSpecs* Specs;     // Pointer to sort spec array.
//    int                         SpecsCount;     // Sort spec count. Most often 1. May be > 1 when ImGuiTableFlags_SortMulti is enabled. May be == 0 when ImGuiTableFlags_SortTristate is enabled.
//    bool                        SpecsDirty;     // Set to true when specs have changed since last time! Use this to sort again, then clear the flag.
//
//    ImGuiTableSortSpecs()       { memset(this, 0, sizeof(*this)); }
//};
//
//// Sorting specification for one column of a table (sizeof == 12 bytes)
//struct ImGuiTableColumnSortSpecs
//{
//    ImGuiID                     ColumnUserID;       // User id of the column (if specified by a TableSetupColumn() call)
//    ImS16                       ColumnIndex;        // Index of the column
//    ImS16                       SortOrder;          // Index within parent ImGuiTableSortSpecs (always stored in order starting from 0, tables sorted on a single criteria will always have a 0 here)
//    ImGuiSortDirection          SortDirection;      // ImGuiSortDirection_Ascending or ImGuiSortDirection_Descending
//
//    ImGuiTableColumnSortSpecs() { memset(this, 0, sizeof(*this)); }
//};

class SymbolBrowserUI : public DebugUI {
  public:
  protected:
    enum class Column : ImGuiID {
        Name,
        Addr,
        FilePath,
        FileSuffixes,
    };
    void DoImGui2() override {
        const SymbolTable *symbol_table = m_beeb_window->GetSymbolTable();

        uint64_t symbols_changed_counter = symbol_table->GetSymbolsChangedCounter();
        if (m_old_symbols_changed_counter != symbols_changed_counter) {
            size_t num_files = symbol_table->GetNumFiles();
            size_t total_num_symbols = 0;
            for (size_t file_index = 0; file_index < num_files; ++file_index) {
                total_num_symbols += symbol_table->GetNumSymbolsInFile(file_index);
            }

            m_order_table.resize(total_num_symbols);
            m_file_cached_data.resize(num_files);
            {
                size_t ref_index = 0;
                for (size_t file_index = 0; file_index < num_files; ++file_index) {
                    size_t num_file_symbols = symbol_table->GetSymbolCountForFile(file_index);
                    for (size_t symbol_index = 0; symbol_index < num_file_symbols; ++symbol_index) {
                        m_order_table[ref_index++] = {file_index, symbol_index};
                    }

                    const SymbolFile *file = symbol_table->GetFileByIndex(file_index);

                    FileCachedData cached_data;

                    cached_data.name = PathGetName(file->file_path);
                    cached_data.suffixes = GetDisplayTextForFileAddressSuffixes(file->address_suffixes);

                    m_file_cached_data[file_index] = std::move(cached_data);
                }
            }

            m_old_symbols_changed_counter = symbols_changed_counter;
        }

        const uint32_t table_flags = ImGuiTableFlags_Resizable | ImGuiTableFlags_Reorderable | ImGuiTableFlags_Hideable | ImGuiTableFlags_ScrollY | ImGuiTableFlags_Sortable | ImGuiTableFlags_SortMulti;
        if (ImGui::BeginTable("symbols_list", 4, table_flags)) {
            ImGui::TableSetupColumn("Name", ImGuiTableColumnFlags_WidthFixed, 0.f, (ImGuiID)Column::Name);
            ImGui::TableSetupColumn("Addr", ImGuiTableColumnFlags_WidthFixed, 0.f, (ImGuiID)Column::Addr);
            ImGui::TableSetupColumn("File", ImGuiTableColumnFlags_WidthFixed, 0.f, (ImGuiID)Column::FilePath);
            ImGui::TableSetupColumn("Suffixes", ImGuiTableColumnFlags_WidthFixed, 0.f, (ImGuiID)Column::FileSuffixes);
            //            ImGui::TableSetupColumn("Suffixes", ImGuiTableColumnFlags_WidthFixed, 0.f);
            //            ImGui::TableSetupColumn("Mode", ImGuiTableColumnFlags_WidthFixed, 0.f);

            ImGui::TableSetupScrollFreeze(0, 1);
            ImGui::TableHeadersRow();

            if (ImGuiTableSortSpecs *specs = ImGui::TableGetSortSpecs()) {
                if (specs->SpecsDirty) {
                    this->Sort(specs->Specs, specs->SpecsCount);
                    specs->SpecsDirty = false;
                }
            }

            for (size_t i = 0; i < m_order_table.size(); ++i) {
                const SymbolRef *ref = &m_order_table[i];
                const FileCachedData *fcd = &m_file_cached_data[ref->file_index];
                const SymbolFile *file = symbol_table->GetFileByIndex(ref->file_index);
                const Symbol *symbol = symbol_table->GetSymbolInFileByIndex(ref->file_index, ref->symbol_index);
                (void)file;

                ImGui::TableNextRow();

                ImGui::TableNextColumn();
                ImGui::TextUnformatted(symbol->name.c_str());

                ImGui::TableNextColumn();
                ImGui::Text("%s%04x", g_hex, symbol->address);

                ImGui::TableNextColumn();
                ImGui::TextUnformatted(fcd->name.c_str());

                ImGui::TableNextColumn();
                ImGui::TextUnformatted(fcd->suffixes.c_str());
            }

            ImGui::EndTable();
        }
    }

  private:
    struct SymbolRef {
        size_t file_index = 0;
        size_t symbol_index = 0;
    };

    // avoid constantly recalculating this stuff.
    struct FileCachedData {
        std::string name;
        std::string suffixes;
    };

    uint64_t m_old_symbols_changed_counter = 0;
    std::vector<SymbolRef> m_order_table;
    std::vector<FileCachedData> m_file_cached_data;

    bool LessThanByName(size_t, const SymbolFile *, const Symbol *sa, size_t, const SymbolFile *, const Symbol *sb) const {
        return sa->name < sb->name;
    }

    bool LessThanByAddr(size_t, const SymbolFile *, const Symbol *sa, size_t, const SymbolFile *, const Symbol *sb) const {
        return sa->address < sb->address;
    }

    bool LessThanByFilePath(size_t ia, const SymbolFile *, const Symbol *, size_t ib, const SymbolFile *, const Symbol *) const {
        return m_file_cached_data[ia].name < m_file_cached_data[ib].name;
    }

    bool LessThanByFileSuffixes(size_t ia, const SymbolFile *, const Symbol *, size_t ib, const SymbolFile *, const Symbol *) const {
        return m_file_cached_data[ia].suffixes < m_file_cached_data[ib].suffixes;
    }

    void Sort(const ImGuiTableColumnSortSpecs *specs, int num_specs) {
        const SymbolTable *symbol_table = m_beeb_window->GetSymbolTable();

        for (int i = 0; i < num_specs; ++i) {
            const ImGuiTableColumnSortSpecs *spec = &specs[i];
            bool (SymbolBrowserUI::*lt_fn)(size_t, const SymbolFile *, const Symbol *, size_t, const SymbolFile *, const Symbol *) const = nullptr;
            switch ((Column)spec->ColumnUserID) {
            default:
                ASSERT(false);
                break;

            case Column::Name:
                lt_fn = &SymbolBrowserUI::LessThanByName;
                break;

            case Column::Addr:
                lt_fn = &SymbolBrowserUI::LessThanByAddr;
                break;

            case Column::FilePath:
                lt_fn = &SymbolBrowserUI::LessThanByFilePath;
                break;

            case Column::FileSuffixes:
                lt_fn = &SymbolBrowserUI::LessThanByFileSuffixes;
            }

            if (lt_fn) {
                std::stable_sort(m_order_table.begin(), m_order_table.end(),
                                 [this, symbol_table, lt_fn, ascending = spec->SortDirection == ImGuiSortDirection_Ascending](const SymbolRef &a, const SymbolRef &b) {
                                     const SymbolFile *fa = symbol_table->GetFileByIndex(a.file_index);
                                     const Symbol *sa = symbol_table->GetSymbolInFileByIndex(a.file_index, a.symbol_index);

                                     const SymbolFile *fb = symbol_table->GetFileByIndex(b.file_index);
                                     const Symbol *sb = symbol_table->GetSymbolInFileByIndex(b.file_index, b.symbol_index);

                                     if (ascending) {
                                         return (this->*lt_fn)(a.file_index, fa, sa, b.file_index, fb, sb);
                                     } else {
                                         return (this->*lt_fn)(b.file_index, fb, sb, a.file_index, fa, sa);
                                     }
                                 });
            }
        }
    }
};

std::unique_ptr<SettingsUI> CreateSymbolBrowserWindow(BeebWindow *beeb_window) {
    return CreateDebugUI<SymbolBrowserUI>(beeb_window, ImVec2(750.f, 300.f));
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

class ElectronULADebugWindow : public DebugUI {
  public:
    void DoImGui2() override {
        const ElectronULA *ula = m_beeb_state->DebugGetElectronULA();
        if (!ula) {
            ImGui::TextUnformatted("No Electron ULA");
            return;
        }

        ImGuiHeader("Display");
        ImGui::BulletText("Display Start: %s%04x", g_hex, ula->display_start_address);

        ImGuiHeader("Misc");
        ImGui::BulletText("Mode: %d (%s)", ula->misc.bits.mode, GetElectronULAMiscModeEnumName(ula->misc.bits.mode));
        ImGui::BulletText("Display Mode: %d", ula->misc.bits.display_mode);
        ImGui::BulletText("Motor: %s", BOOL_STR_ON_OFF(ula->misc.bits.motor));
        ImGui::BulletText("Caps Lock: %s", BOOL_STR_ON_OFF(ula->misc.bits.caps_lock));

        ImGuiHeader("Paging");
        ImGui::BulletText("Bank: %d (%s%x)", ula->romsel, g_hex, ula->romsel);

        ImGuiHeader("IRQ Flags");
        ImGui::BulletText("Power On: %s", BOOL_STR(ula->irq.bits.power_on));
        this->IRQFlags(ula->irq);

        ImGuiHeader("IRQ Mask");
        this->IRQFlags(ula->irq_mask);

        ImGuiHeader("Palette");
        for (uint16_t i = 0; i < 16; ++i) {
            ImGuiIDPusher pusher(i);
            ElectronPaletteEntry entry = ula->palette[i];

            ImGui::Text("%u. ", i);
            ImGui::SameLine();
            ImGui::ColorButton("", COLOUR_COLOURS[entry.value & 7]);
            ImGui::SameLine();
            ImGui::TextUnformatted(COLOUR_NAMES[entry.value & 7]);
        }
    }

  protected:
  private:
    void IRQFlags(ElectronIRQ irq) {
        ImGui::BulletText("Display End: %s", BOOL_STR(irq.bits.display_end));
        ImGui::BulletText("RTC: %s", BOOL_STR(irq.bits.rtc));
        ImGui::BulletText("Rx Data Full: %s", BOOL_STR(irq.bits.rx_data_full));
        ImGui::BulletText("Tx Data Empty: %s", BOOL_STR(irq.bits.tx_data_empty));
        ImGui::BulletText("High Tone: %s", BOOL_STR(irq.bits.high_tone));
    }
};

std::unique_ptr<SettingsUI> CreateElectronULADebugWindow(BeebWindow *beeb_window) {
    return CreateDebugUI<ElectronULADebugWindow>(beeb_window, ImVec2(400.f, 250.f));
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

#if ENABLE_TAPE
// TODO: maybe this will end up a generic UEF debug window, but, for now, it is
// like this.
class TapeDebugWindow : public DebugUI {
  public:
    void DoImGui2() override {
        std::shared_ptr<const UEFReader> tape = m_beeb_state->DebugGetTape();
        if (!tape) {
            ImGui::TextUnformatted("No tape selected");
            return;
        }

        size_t num_chunks = tape->GetNumChunks();
        ImGui::Text("%zu chunks", num_chunks);

        for (size_t chunk_index = 0; chunk_index < num_chunks; ++chunk_index) {
            UEFChunk chunk = tape->GetChunkByIndex(chunk_index);

            char label[100];
            if (const char *description = GetUEFChunkDescription(chunk.id)) {
                snprintf(label, sizeof label, "%zu. 0x%04" PRIx16 ": %s", chunk_index, chunk.id, description);
            } else {
                snprintf(label, sizeof label, "%zu. 0x%04" PRIx16, chunk_index, chunk.id);
            }

            if (ImGui::CollapsingHeader(label)) {
                switch (chunk.id) {
                default:
                    {
                        uint32_t row_width = 16;
                        ImGui::Text("Size: 0x%" PRIx32 " (%" PRIu32 ")", chunk.size, chunk.size);

                        for (uint32_t row_offset = 0; row_offset < chunk.size; row_offset += row_width) {
                            char row[1000], *dest = row;
                            size_t i = 0;
                            int n;

                            n = snprintf(row, sizeof row - i, "%08" PRIx32 ":", row_offset);
                            dest += n >= 0 ? (size_t)n : 0;

                            for (uint32_t column_offset = 0; column_offset < row_width; ++column_offset) {
                                uint32_t offset = row_offset + column_offset;
                                if (offset < chunk.size) {
                                    uint8_t byte = chunk.data[offset];

                                    *dest++ = ' ';
                                    *dest++ = HEX_CHARS_UC[byte >> 4];
                                    *dest++ = HEX_CHARS_UC[byte & 0xf];
                                } else {
                                    *dest++ = ' ';
                                    *dest++ = ' ';
                                    *dest++ = ' ';
                                }
                            }

                            *dest++ = ' ';
                            *dest++ = ' ';

                            for (uint32_t column_offset = 0; column_offset < row_width; ++column_offset) {
                                uint32_t offset = row_offset + column_offset;

                                if (offset < chunk.size) {
                                    uint8_t byte = chunk.data[offset];
                                    if (byte >= 32 && byte < 127) {
                                        *dest++ = (char)byte;
                                    } else {
                                        *dest++ = '.';
                                    }
                                } else {
                                    *dest++ = ' ';
                                }
                            }

                            *dest++ = '\n';
                            *dest++ = 0;

                            ASSERT(dest <= row + sizeof row);

                            ImGui::TextUnformatted(row);
                        }
                    }
                    break;
                }
            }
        }
    }

  protected:
  private:
};
#endif

std::unique_ptr<SettingsUI> CreateTapeDebugWindow(BeebWindow *beeb_window) {
#if ENABLE_TAPE
    return CreateDebugUI<TapeDebugWindow>(beeb_window);
#else
    (void)beeb_window;
    return nullptr;
#endif
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

class Plus1DebugWindow : public DebugUI {
  public:
    void DoImGui2() override {
        const Plus1 *plus1 = m_beeb_state->DebugGetPlus1();
        if (!plus1) {
            ImGui::TextUnformatted("No Plus 1");
            return;
        }

        DoBeebStateAnalogueValuesGui(m_beeb_state);

        ImGuiHeader("Status");
        Plus1Status status = plus1->GetStatus();
        ImGui::BulletText("Printer Busy: %s", BOOL_STR(status.bits.printer_busy));
        ImGui::BulletText("ADC Busy: %s", BOOL_STR(status.bits.adc_busy));
        ImGui::BulletText("Fire 1: %s", BOOL_STR(status.bits.fire1));
        ImGui::BulletText("Fire 2: %s", BOOL_STR(status.bits.fire2));
    }

  protected:
  private:
};

std::unique_ptr<SettingsUI> CreatePlus1DebugWindow(BeebWindow *beeb_window) {
    return CreateDebugUI<Plus1DebugWindow>(beeb_window, ImVec2(400.f, 250.f));
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

class TVDebugWindow : public DebugUI {
  public:
    void DoImGui2() override {
        TVOutput *tv = m_beeb_window->GetMutableTV();

        {
            uint64_t vretrace_time = tv->m_last_vretrace_start_time.n - tv->m_last_last_vretrace_start_time.n;

            double scanline_microsec = tv->m_scanline_time * .5;
            double frame_microsec = vretrace_time * .5;

            double scanline_hz = 1e6 / scanline_microsec;
            double frame_hz = 1e6 / frame_microsec;

            ImGui::Text("Scanline time: %.1f " MICROSECONDS_UTF8 " (%.1f Hz)", scanline_microsec, scanline_hz);
            ImGui::Text("Frame time: %.1f " MICROSECONDS_UTF8 " (%.1f Hz)", frame_microsec, frame_hz);
        }

        ImGuiHeader("Debug display");

        ImGui::Checkbox("1.0 " MICROSECONDS_UTF8, &tv->show_usec_markers);
        ImGui::SameLine();
        ImGui::Checkbox("0.5 " MICROSECONDS_UTF8, &tv->show_half_usec_markers);

        ImGui::Checkbox("CRTC rows", &tv->show_6845_row_markers);
        ImGui::Checkbox("Display enable", &tv->show_6845_dispen_markers);
        ImGui::Checkbox("Data", &tv->show_data_markers);
        ImGui::Checkbox("Address", &tv->show_address_markers);
        ImGui::Checkbox("Show TV beam position", &tv->show_beam_position);

#if BUILD_TYPE_Debug
        ImGuiHeader("Tweakables");

        ImGui::SliderFloat("Left X", &tv->m_left_x_scale, 0.f, 1.f);
#endif
    }

  protected:
  private:
};

std::unique_ptr<SettingsUI> CreateTVDebugWindow(BeebWindow *beeb_window) {
    return CreateDebugUI<TVDebugWindow>(beeb_window, ImVec2(400.f, 250.f));
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

#else

std::unique_ptr<SettingsUI> CreateSystemDebugWindow(BeebWindow *) {
    return nullptr;
}

std::unique_ptr<SettingsUI> CreateHost6502DebugWindow(BeebWindow *) {
    return nullptr;
}

std::unique_ptr<SettingsUI> CreateParasite6502DebugWindow(BeebWindow *) {
    return nullptr;
}

std::unique_ptr<SettingsUI> CreateHostMemoryDebugWindow(BeebWindow *) {
    return nullptr;
}

std::unique_ptr<SettingsUI> CreateParasiteMemoryDebugWindow(BeebWindow *) {
    return nullptr;
}

std::unique_ptr<SettingsUI> CreateExtMemoryDebugWindow(BeebWindow *) {
    return nullptr;
}

std::unique_ptr<SettingsUI> CreateHostDisassemblyDebugWindow(BeebWindow *, bool) {
    return nullptr;
}

std::unique_ptr<SettingsUI> CreateParasiteDisassemblyDebugWindow(BeebWindow *, bool) {
    return nullptr;
}

std::unique_ptr<SettingsUI> CreateCRTCDebugWindow(BeebWindow *) {
    return nullptr;
}

std::unique_ptr<SettingsUI> CreateVideoULADebugWindow(BeebWindow *) {
    return nullptr;
}

std::unique_ptr<SettingsUI> CreateSystemVIADebugWindow(BeebWindow *) {
    return nullptr;
}

std::unique_ptr<SettingsUI> CreateUserVIADebugWindow(BeebWindow *) {
    return nullptr;
}

std::unique_ptr<SettingsUI> CreateNVRAMDebugWindow(BeebWindow *) {
    return nullptr;
}

std::unique_ptr<SettingsUI> CreateSN76489DebugWindow(BeebWindow *) {
    return nullptr;
}

std::unique_ptr<SettingsUI> CreatePagingDebugWindow(BeebWindow *) {
    return nullptr;
}

std::unique_ptr<SettingsUI> CreatePagingBrowserDebugWindow(BeebWindow *) {
    return nullptr;
}

std::unique_ptr<SettingsUI> CreateBreakpointsDebugWindow(BeebWindow *) {
    return nullptr;
}

std::unique_ptr<SettingsUI> CreatePixelMetadataDebugWindow(BeebWindow *) {
    return nullptr;
}

std::unique_ptr<SettingsUI> CreateHostStackDebugWindow(BeebWindow *) {
    return nullptr;
}

std::unique_ptr<SettingsUI> CreateParasiteStackDebugWindow(BeebWindow *) {
    return nullptr;
}

std::unique_ptr<SettingsUI> CreateTubeDebugWindow(BeebWindow *) {
    return nullptr;
}

std::unique_ptr<SettingsUI> CreateADCDebugWindow(BeebWindow *) {
    return nullptr;
}

std::unique_ptr<SettingsUI> CreateDigitalJoystickDebugWindow(BeebWindow *) {
    return nullptr;
}

std::unique_ptr<SettingsUI> CreateKeyboardDebugWindow(BeebWindow *) {
    return nullptr;
}

std::unique_ptr<SettingsUI> CreateMouseDebugWindow(BeebWindow *) {
    return nullptr;
}

std::unique_ptr<SettingsUI> CreateWD1770DebugWindow(BeebWindow *) {
    return nullptr;
}

std::unique_ptr<SettingsUI> CreateDiskDriveDebugWindow(BeebWindow *) {
    return nullptr;
}

std::unique_ptr<SettingsUI> CreateHardDiskDebugWindow(BeebWindow *) {
    return nullptr;
}

std::unique_ptr<SettingsUI> CreateSCSIDebugWindow(BeebWindow *) {
    return nullptr;
}

std::unique_ptr<SettingsUI> CreateSerialDebugWindow(BeebWindow *) {
    return nullptr;
}

std::unique_ptr<SettingsUI> CreateSymbolGroupManagementWindow(BeebWindow *) {
    return nullptr;
}

std::unique_ptr<SettingsUI> CreateSymbolBrowserWindow(BeebWindow *) {
    return nullptr;
}

std::unique_ptr<SettingsUI> CreateElectronULADebugWindow(BeebWindow *) {
    return nullptr;
}

std::unique_ptr<SettingsUI> CreateTapeDebugWindow(BeebWindow *) {
    return nullptr;
}

std::unique_ptr<SettingsUI> CreatePlus1DebugWindow(BeebWindow *) {
    return nullptr;
}

std::unique_ptr<SettingsUI> CreateTVDebugWindow(BeebWindow *) {
    return nullptr;
}

#endif
