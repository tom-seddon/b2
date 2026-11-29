#include <shared/system.h>
#include "json.h"
#include <shared/enums.h>
#include "load_save_config_nlohmann_json.h"
#include <map>
#include <string>
#include "BeebWindow.h"
#include "BeebWindows.h"
#include "TraceUI.h"
#include <beeb/BBCMicro.h>
#include "load_save.h"
#include "BeebLinkHTTPHandler.h"
#include "b2.h"
#include "joysticks.h"
#include <beeb/DiscInterface.h>
#include <shared/strings.h>
#include <shared/file_io.h>

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

static const std::string RECENT_PATHS = "recent_paths";
//static const std::string PATHS = "paths";
static const std::string OLD_KEYMAPS = "keymaps";
static const std::string NEW_KEYMAPS = "new_keymaps";
//static const std::string KEYS = "keys";
static const std::string OLD_CONFIGS = "configs";
static const std::string NEW_CONFIGS = "new_configs";
//static const std::string OS = "os";
static const std::string TYPE = "type";
//static const std::string ROMS = "roms";
//static const std::string WRITEABLE = "writeable";
//static const std::string FILE_NAME = "file_name";
//static const std::string NAME = "name";
static const std::string DISC_INTERFACE = "disc_interface";
static const std::string TRACE = "trace";
static const std::string WINDOWS = "windows";
//static const std::string KEYSYMS = "keysyms";
static const std::string KEYCODE = "keycode";
static const std::string SHORTCUTS = "shortcuts";
//static const std::string PREFER_SHORTCUTS = "prefer_shortcuts";
static const std::string GLOBALS = "globals";
static const std::string BEEBLINK = "beeblink";
//static const std::string URLS = "urls";
static const std::string NVRAM = "nvram";
//static const std::string STANDARD_ROM = "standard_rom";
static const std::string PARASITE = "parasite";
static const std::string PARASITE_OS = "parasite_os";
//static const std::string PARASITE_OS_MASTER_TURBO = "parasite_os_master_turbo";
//static const std::string PARASITE_OS_EXTERNAL_3MHZ_65C02 = "parasite_os_external_3MHz_65c02";
static const std::string JOYSTICKS = "joysticks";
//static const std::string DEVICE_NAMES = "device_names";
//static const std::string SWAP_JOYSTICKS_WHEN_SHARED = "swap_joysticks_when_shared";
static const std::string SELECTOR_DIALOG_PERSISTENT_DATA = "selector_dialog_persistent_data";
//static const std::string SHOW_BBC_KEYBOARD_UI = "show_bbc_keyboard_ui";
//static const std::string SHOW_MASTER_KEYBOARD_UI = "show_master_keyboard_ui";
//static const std::string SHOW_COMPACT_KEYBOARD_UI = "show_compact_keyboard_ui";
//static const std::string SHOW_ELECTRON_KEYBOARD_UI = "show_electron_keyboard_ui";

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

struct ConfigExtra {
    bool video_nula = BeebConfig::DEFAULT_VIDEO_NULA;
};
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(ConfigExtra, video_nula);

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

// TODO: template helper grab bag that needs a bit of tidying up.

template <class T>
static bool TryGet(T *result, const nlohmann::json &j, Messages *msg) {
    try {
        *result = j.template get<T>();
        return true;
    } catch (nlohmann::json::exception &ex) {
        *result = T();
        msg->e.f("JSON error: %s\n", ex.what());
        return false;
    }
}

template <class T>
static bool TryGet(T *result, const nlohmann::json &j, const std::string &key, Messages *msg) {
    if (j.count(key) == 0) {
        *result = T();
        return true;
    } else {
        bool good = TryGet(result, j.at(key), msg);
        return good;
    }
}

static const nlohmann::json *GetValue(const nlohmann::json &object, const std::string &key) {
    nlohmann::json::const_iterator it = object.find(key);
    if (it == object.end()) {
        return nullptr;
    }

    return &it.value();
}

template <class T>
static bool GetValuePtr(const T **value_ptr, const nlohmann::json &object, const std::string &key) {
    const nlohmann::json *value = GetValue(object, key);
    if (!value) {
        return false;
    }

    *value_ptr = value->get_ptr<const T *>();
    if (!*value_ptr) {
        return false;
    }

    return true;
}

template <class T>
static bool GetValue(T *value_ptr, const nlohmann::json &object, const std::string &key) {
    const T *tmp_value_ptr;
    if (!GetValuePtr(&tmp_value_ptr, object, key)) {
        return false;
    }

    *value_ptr = *tmp_value_ptr;
    return true;
}

template <class T>
static bool GetEnumValue(T *value_ptr, const nlohmann::json &object, const std::string &key) {
    const std::string *value_str;
    if (!GetValuePtr(&value_str, object, key)) {
        return false;
    }

    const EnumValue *found_value = nullptr;
    const EnumTraitsBase *traits = GetEnumTraits<T>();
    for (const EnumValue *value = traits->first_value; value; value = value->next) {
        if (*value_str == value->name) {
            found_value = value;
            break;
        }
    }

    if (!found_value) {
        return false;
    }

    *value_ptr = (T)found_value->value;
    return true;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

bool LoadConfigPartial(BeebConfig *config, const nlohmann::json &j, Messages *msg) {
    return TryGet(config, j, msg);
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

nlohmann::json SaveConfigPartial(const BeebConfig &config) {
    return config;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

bool LoadTrace(TraceUISettings *settings, const nlohmann::json &j, Messages *msg) {
    return TryGet(settings, j, msg);
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

nlohmann::json SaveTrace() {
    return GetDefaultTraceUISettings();
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

#define KEY(NAME) static const std::string key_##NAME = #NAME;

// some bits I named wrongly...
KEY(filter_bbc);
KEY(auto_scale);
KEY(manual_scale);

// some annoying one-offs
KEY(keymap);
KEY(window_placement);
KEY(popup_persistent_data);

bool LoadWindows(const nlohmann::json &j, Messages *msg) {
    TryGet(&BeebWindows::defaults, j, msg);

    TryGet(&BeebWindows::defaults.display_filter, j, key_filter_bbc, msg);
    TryGet(&BeebWindows::defaults.display_auto_scale, j, key_auto_scale, msg);
    TryGet(&BeebWindows::defaults.display_manual_scale, j, key_manual_scale, msg);

    std::string keymap_name;
    if (TryGet(&keymap_name, j, key_keymap, msg)) {
        if (!keymap_name.empty()) {
            BeebWindows::defaults.keymap = BeebWindows::FindBeebKeymapByName(keymap_name);
            if (!BeebWindows::defaults.keymap) {
                msg->w.f("default keymap unknown: %s\n", keymap_name.c_str());
                BeebWindows::defaults.keymap = BeebWindows::GetDefaultBeebKeymap();
            }
        }
    }

    std::string placement_str;
    if (TryGet(&placement_str, j, key_window_placement, nullptr)) {
        std::vector<uint8_t> placement_data;
        if (GetDataFromHexString(&placement_data, placement_str)) {
            BeebWindows::SetLastWindowPlacementData(std::move(placement_data));
        }
    }

    if (j.count(key_popup_persistent_data) > 0) {
        const nlohmann::json &j_ppds = j.at(key_popup_persistent_data);

        if (j_ppds.is_object()) {
            for (int i = 0; i < BeebWindowPopupType_MaxValue; ++i) {
                const char *popup_type_name = GetBeebWindowPopupTypeEnumName(i);

                if (j_ppds.count(popup_type_name) > 0) {
                    BeebWindows::defaults.popup_persistent_data[i] = j_ppds.at(popup_type_name);
                }
            }
        }
    }

    return true;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

nlohmann::json SaveWindows() {
    nlohmann::json j = BeebWindows::defaults;

    j[key_filter_bbc] = BeebWindows::defaults.display_filter;
    j[key_auto_scale] = BeebWindows::defaults.display_auto_scale;
    j[key_manual_scale] = BeebWindows::defaults.display_manual_scale;

    if (BeebWindows::defaults.keymap) {
        j[key_keymap] = BeebWindows::defaults.keymap->GetName();
    }

    const std::vector<uint8_t> &placement_data = BeebWindows::GetLastWindowPlacementData();
    if (!placement_data.empty()) {
        j[key_window_placement] = GetHexStringFromData(placement_data);
    }

    {
        nlohmann::json j_ppds = nlohmann::json::object_t{};
        for (int i = 0; i < BeebWindowPopupType_MaxValue; ++i) {
            const nlohmann::json *j_ppd = &BeebWindows::defaults.popup_persistent_data[i];
            if (!j_ppd->is_null()) {
                j_ppds[GetBeebWindowPopupTypeEnumName(i)] = *j_ppd;
            }
        }
        j[key_popup_persistent_data] = j_ppds;
    }

    return j;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

struct RecentPathsEntryJSON {
    std::vector<std::string> paths;
};
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(RecentPathsEntryJSON, paths);

static bool LoadRecentPaths(const nlohmann::json &j_recent_paths, Messages *msg) {
    std::map<std::string, RecentPathsEntryJSON> paths_by_name;

    std::string exc_what;
    if (!LoadJSON(&paths_by_name, j_recent_paths, &exc_what)) {
        msg->e.f("%s: %s\n", exc_what.c_str(), RECENT_PATHS.c_str());
        return false;
    }

    const std::vector<RecentPaths *> *all_paths = GetAllRecentPaths();

    for (auto &name_and_paths : paths_by_name) {
        RecentPaths *found_paths = nullptr;
        for (RecentPaths *paths : *all_paths) {
            if (paths->name == name_and_paths.first) {
                found_paths = paths;
                break;
            }
        }

        found_paths->SetPaths(std::move(name_and_paths.second.paths));
    }

    return true;
}

static nlohmann::json SaveRecentPaths() {
    std::map<std::string, RecentPathsEntryJSON> paths_by_name;

    const std::vector<RecentPaths *> *all_paths = GetAllRecentPaths();

    for (const RecentPaths *paths : *all_paths) {
        if (paths->GetNumPaths() > 0) {
            paths_by_name[paths->name].paths = paths->GetPaths();
        }
    }

    return paths_by_name;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

struct KeymapKeyJSON {
    std::optional<SDL_Scancode> scancode;
    std::optional<uint32_t> keycode;
};

struct KeymapJSON {
    std::string name;
    bool keysyms = false;
    bool prefer_shortcuts = false;
    bool show_bbc_keyboard_ui = true;
    bool show_master_keyboard_ui = true;
    bool show_compact_keyboard_ui = true;
    bool show_electron_keyboard_ui = true;
    std::map<std::string, std::vector<KeymapKeyJSON>> keys;
};
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(KeymapJSON, name, keysyms, prefer_shortcuts, show_bbc_keyboard_ui, show_master_keyboard_ui, show_compact_keyboard_ui, show_electron_keyboard_ui, keys);

static void to_json(nlohmann::json &j, const KeymapKeyJSON &k) {
    if (k.scancode.has_value()) {
        const char *name = SDL_GetScancodeName(*k.scancode);
        if (strlen(name) > 0) {
            j = name;
        } else {
            j = *k.scancode;
        }

        return;
    } else if (k.keycode.has_value()) {
        uint32_t keycode = *k.keycode;
        if ((keycode & ~PCKeyModifier_All) != 0) {
            j = nlohmann::json::object();

            for (uint32_t mask = PCKeyModifier_Begin; mask != PCKeyModifier_End; mask <<= 1) {
                if (keycode & mask) {
                    j[GetPCKeyModifierEnumName(mask)] = true;
                }
            }

            uint32_t sdl_keycode = keycode & ~PCKeyModifier_All;
            const char *keycode_name = SDL_GetKeyName((SDL_Keycode)sdl_keycode);
            if (strlen(keycode_name) == 0) {
                j[KEYCODE] = (int64_t)sdl_keycode;
            } else {
                j[KEYCODE] = keycode_name;
            }

            return;
        }
    }

    j = nullptr;
}

static void from_json(const nlohmann::json &j, KeymapKeyJSON &k) {
    if (j.is_string()) {
        k.scancode = SDL_GetScancodeFromName(j.get_ref<const std::string &>().c_str());
        // (and if it ends up unknown, so be it)
    } else if (j.is_number()) {
        k.scancode = (SDL_Scancode)j.get<uint32_t>();
    } else if (j.is_object()) {
        if (const nlohmann::json *j_keycode = GetValue(j, KEYCODE)) {
            if (j_keycode->is_string()) {
                const std::string *keycode_name = j_keycode->get_ptr<const std::string *>();
                uint32_t keycode = (uint32_t)SDL_GetKeyFromName(keycode_name->c_str());
                if (keycode == 0) {
                    throw nlohmann::json::type_error::create(302, "unknown keycode: " + *keycode_name, nullptr);
                }
                k.keycode = keycode;
            } else if (j_keycode->is_number()) {
                k.keycode = j_keycode->get<uint32_t>();
            } else {
                throw nlohmann::json::type_error::create(302, "keycode not string/number", nullptr);
            }

            for (uint32_t mask = PCKeyModifier_Begin; mask != PCKeyModifier_End; mask <<= 1) {
                bool value;
                if (GetValue(&value, j, GetPCKeyModifierEnumName(mask))) {
                    if (value) {
                        *k.keycode |= mask;
                    }
                }
            }
        }
    } else {
        throw nlohmann::json::type_error::create(302, "keymap key not string/object", nullptr);
    }
}

static bool LoadKeymaps(const nlohmann::json &j_keymaps, const std::string &keymaps_name, Messages *msg) {
    if (!j_keymaps.is_array()) {
        msg->e.f("not an array: %s\n", keymaps_name.c_str());
        return false;
    }

    std::string exc_what;

    for (size_t keymap_idx = 0; keymap_idx < j_keymaps.size(); ++keymap_idx) {
        const nlohmann::json &j_keymap = j_keymaps[keymap_idx];

        KeymapJSON keymap_partial;
        if (!LoadJSON(&keymap_partial, j_keymap, &exc_what)) {
            msg->e.f("%s: %s[%zu]\n", exc_what.c_str(), keymaps_name.c_str(), keymap_idx);
            continue;
        }

        BeebKeymap keymap(keymap_partial.name, keymap_partial.keysyms);

        if (keymap_partial.keysyms) {
            for (const auto &beeb_name_and_pc_keys : keymap_partial.keys) {
                BeebKeySym beeb_sym = GetBeebKeySymByName(beeb_name_and_pc_keys.first.c_str());
                if (beeb_sym < 0) {
                    msg->w.f("unknown BBC keysym: %s\n", beeb_name_and_pc_keys.first.c_str());
                    continue;
                }

                for (const KeymapKeyJSON &key : beeb_name_and_pc_keys.second) {
                    if (key.keycode.has_value()) {
                        keymap.SetMapping(*key.keycode, (int8_t)beeb_sym, true);
                    }
                }
            }
        } else {
            for (const auto &beeb_name_and_pc_keys : keymap_partial.keys) {
                BeebKey beeb_key = GetBeebKeyByName(beeb_name_and_pc_keys.first.c_str());
                if (beeb_key < 0) {
                    msg->w.f("unknown BBC key: %s\n", beeb_name_and_pc_keys.first.c_str());
                    continue;
                }

                for (const KeymapKeyJSON &key : beeb_name_and_pc_keys.second) {
                    if (key.scancode.has_value()) {
                        keymap.SetMapping(*key.scancode, (int8_t)beeb_key, true);
                    }
                }
            }
        }

        keymap.SetPreferShortcuts(keymap_partial.prefer_shortcuts);
        keymap.show_bbc_keyboard_ui = keymap_partial.show_bbc_keyboard_ui;
        keymap.show_master_keyboard_ui = keymap_partial.show_master_keyboard_ui;
        keymap.show_compact_keyboard_ui = keymap_partial.show_compact_keyboard_ui;
        keymap.show_electron_keyboard_ui = keymap_partial.show_electron_keyboard_ui;

        BeebWindows::AddBeebKeymap(std::move(keymap));
    }

    return true;
}

static nlohmann::json SaveKeymaps() {
    nlohmann::json j_keymaps = nlohmann::json::array();

    for (size_t i = 0; i < BeebWindows::GetNumBeebKeymaps(); ++i) {
        const BeebKeymap *keymap = BeebWindows::GetBeebKeymapByIndex(i);

        KeymapJSON keymap_partial;
        keymap_partial.name = keymap->GetName();
        keymap_partial.keysyms = keymap->IsKeySymMap();
        keymap_partial.prefer_shortcuts = keymap->GetPreferShortcuts();
        keymap_partial.show_bbc_keyboard_ui = keymap->show_bbc_keyboard_ui;
        keymap_partial.show_master_keyboard_ui = keymap->show_master_keyboard_ui;
        keymap_partial.show_compact_keyboard_ui = keymap->show_compact_keyboard_ui;
        keymap_partial.show_electron_keyboard_ui = keymap->show_electron_keyboard_ui;

        if (keymap->IsKeySymMap()) {
            for (int beeb_sym = 0; beeb_sym < 128; ++beeb_sym) {
                const char *beeb_sym_name = GetBeebKeySymName((BeebKeySym)beeb_sym);
                if (!beeb_sym_name) {
                    continue;
                }

                const uint32_t *keycodes = keymap->GetPCKeysForValue((int8_t)beeb_sym);
                if (!keycodes) {
                    continue;
                }

                std::vector<KeymapKeyJSON> *keys = &keymap_partial.keys[beeb_sym_name];

                for (const uint32_t *keycode = keycodes; *keycode != 0; ++keycode) {
                    KeymapKeyJSON key;
                    key.keycode = *keycode;
                    keys->push_back(key);
                }
            }
        } else {
            for (int beeb_key = 0; beeb_key < 128; ++beeb_key) {
                const char *beeb_key_name = GetBeebKeyName((BeebKey)beeb_key);
                if (!beeb_key_name) {
                    continue;
                }

                const uint32_t *pc_keys = keymap->GetPCKeysForValue((int8_t)beeb_key);
                if (!pc_keys) {
                    continue;
                }

                std::vector<KeymapKeyJSON> *keys = &keymap_partial.keys[beeb_key_name];

                for (const uint32_t *scancode = pc_keys; *scancode != 0; ++scancode) {
                    KeymapKeyJSON key;
                    key.scancode = (SDL_Scancode)*scancode;
                    keys->push_back(key);
                }
            }
        }

        nlohmann::json j_keymap = keymap_partial;
        j_keymaps.push_back(std::move(j_keymap));
    }

    return j_keymaps;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

static bool LoadShortcuts(const nlohmann::json &j_shortcuts, Messages *msg) {
    std::map<std::string, std::map<std::string, std::vector<KeymapKeyJSON>>> keys_by_cmd_by_window;

    std::string exc_what;
    if (!LoadJSON(&keys_by_cmd_by_window, j_shortcuts, &exc_what)) {
        msg->e.f("%s: %s\n", exc_what.c_str(), SHORTCUTS.c_str());
        return false;
    }

    for (const auto &window_and_keys_by_cmd : keys_by_cmd_by_window) {
        // TODO: bleargh. Should be storing these by name, not display text!
        CommandTable2 *table2 = FindCommandTable2ByDisplayText(window_and_keys_by_cmd.first);
        if (!table2) {
            msg->w.f("unknown command table: %s\n", window_and_keys_by_cmd.first.c_str());
            continue;
        }

        for (const auto &cmd_and_keys : window_and_keys_by_cmd.second) {
            Command2 *command2 = table2->FindCommandByName(cmd_and_keys.first);
            if (!command2) {
                msg->w.f("unknown %s command: %s\n", window_and_keys_by_cmd.first.c_str(), cmd_and_keys.first.c_str());
                continue;
            }

            table2->ClearMappingsByCommand(command2);

            for (const KeymapKeyJSON &key : cmd_and_keys.second) {
                if (key.keycode.has_value()) {
                    table2->AddMapping(*key.keycode, command2);
                }
            }
        }
    }

    return true;
}

static nlohmann::json SaveShortcuts() {
    std::map<std::string, std::map<std::string, std::vector<KeymapKeyJSON>>> keys_by_cmd_by_window;

    ForEachCommandTable2([&keys_by_cmd_by_window](CommandTable2 *table) -> void {
        // TODO: bleargh. Should be storing these by name, not display text!
        std::map<std::string, std::vector<KeymapKeyJSON>> *keys_by_cmd = &keys_by_cmd_by_window[table->GetDisplayText()];

        table->ForEachCommand([table, keys_by_cmd](Command2 *command) -> void {
            bool are_defaults;
            if (const std::vector<uint32_t> *pc_keys = table->GetPCKeysForCommand(&are_defaults, command)) {
                if (!are_defaults) {
                    std::vector<KeymapKeyJSON> *keys = &(*keys_by_cmd)[command->GetName()];

                    for (uint32_t pc_key : *pc_keys) {
                        KeymapKeyJSON key;
                        key.keycode = pc_key;
                        keys->push_back(key);
                    }
                }
            }
        });
    });

    return keys_by_cmd_by_window;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

struct BeebLinkJSON {
    std::vector<std::string> urls;
};
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(BeebLinkJSON, urls);

static bool LoadBeebLink(const nlohmann::json &j_beeblink, Messages *msg) {
    std::vector<std::string> urls;

    BeebLinkJSON beeblink;

    std::string exc_what;
    if (!LoadJSON(&beeblink, j_beeblink, &exc_what)) {
        msg->e.f("%s: %s\n", exc_what.c_str(), BEEBLINK.c_str());
        return false;
    }

    BeebLinkHTTPHandler::SetServerURLs(beeblink.urls);
    return true;
}

static nlohmann::json SaveBeebLink() {
    BeebLinkJSON beeblink;

    beeblink.urls = BeebLinkHTTPHandler::GetServerURLs();

    return beeblink;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

static bool LoadConfigs(const nlohmann::json &j_configs, const std::string &configs_path, Messages *msg) {
    std::string exc_what;

    if (!j_configs.is_array()) {
        msg->e.f("not an array: %s\n", configs_path.c_str());
        return false;
    }

    for (size_t config_idx = 0; config_idx < j_configs.size(); ++config_idx) {
        const nlohmann::json &j_config = j_configs[config_idx];

        std::string json_path = strprintf("%s[%zu]", configs_path.c_str(), config_idx);

        if (!j_config.is_object()) {
            msg->e.f("not an object: %s\n", json_path.c_str());
            continue;
        }

        BeebConfig config;

        if (!LoadJSON(&config, j_config, &exc_what)) {
            msg->e.f("%s: %s\n", exc_what.c_str(), json_path.c_str());
            continue;
        }

        if (config.name.empty()) {
            continue;
        }

        if (!GetEnumValue(&config.type_id, j_config, TYPE)) {
            // Assume this is actually a valid config, just not supported by
            // this version of b2. Note its JSON contents but do no more.
            config.SetJSONData(j_config);
        } else {
            std::string disc_interface_name;
            if (GetValue(&disc_interface_name, j_config, DISC_INTERFACE)) {
                config.disc_interface = FindDiscInterfaceByConfigName(disc_interface_name.c_str());
                if (!config.disc_interface) {
                    msg->w.f("unknown disc interface: %s\n", disc_interface_name.c_str());
                }
            }

            bool parasite;
            if (GetValue(&parasite, j_config, PARASITE)) {
                if (parasite) {
                    config.parasite_type = BBCMicroParasiteType_MasterTurbo;
                } else {
                    config.parasite_type = BBCMicroParasiteType_None;
                }
            }

            if (const nlohmann::json *j_parasite_os = GetValue(j_config, PARASITE_OS)) {
                BeebConfig::ROM parasite_os;
                if (!LoadJSON(&parasite_os, *j_parasite_os, &exc_what)) {
                    msg->w.f("%s: %s.%s\n", exc_what.c_str(), json_path.c_str(), PARASITE_OS.c_str());
                    continue;
                }

                config.parasite_os_external_3MHz_65c02 = parasite_os;
                config.parasite_os_master_turbo = parasite_os;
            }

            std::string nvram_hex;
            if (GetValue(&nvram_hex, j_config, NVRAM)) {
                if (!GetDataFromHexString(&config.nvram, nvram_hex)) {
                    config.nvram.clear();
                }
            }
        }

        BeebWindows::AddConfig(std::move(config));
    }

    return true;
}

static nlohmann::json SaveConfigs() {
    nlohmann::json j_configs = nlohmann::json::array();

    for (size_t config_idx = 0; config_idx < BeebWindows::GetNumConfigs(); ++config_idx) {
        const BeebConfig *config = BeebWindows::GetConfigByIndex(config_idx);

        if (const nlohmann::json *j_data = config->GetJSONData()) {
            j_configs.push_back(*j_data);
        } else {
            nlohmann::json j_config = *config;

            j_config[TYPE] = config->type_id;

            if (config->disc_interface) {
                j_config[DISC_INTERFACE] = config->disc_interface->config_name;
            } else {
                j_config[DISC_INTERFACE] = nullptr;
            }

            if (!config->nvram.empty()) {
                j_config[NVRAM] = GetHexStringFromData(config->nvram);
            }

            j_configs.push_back(std::move(j_config));
        }
    }

    return j_configs;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

struct JoysticksJSON {
    std::vector<std::string> device_names;
    bool swap_joysticks_when_shared = false;
};
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(JoysticksJSON, device_names, swap_joysticks_when_shared);

static bool LoadJoysticks(const nlohmann::json &j_joysticks, Messages *msg) {
    JoysticksJSON joysticks;

    std::string exc_what;
    if (!LoadJSON(&joysticks, j_joysticks, &exc_what)) {
        msg->e.f("%s: %s\n", exc_what.c_str(), JOYSTICKS.c_str());
        return false;
    }

    JoysticksConfig config;
    for (uint8_t i = 0; i < joysticks.device_names.size() && i < NUM_BEEB_JOYSTICKS; ++i) {
        config.device_names[i] = joysticks.device_names[i];
    }

    config.swap_joysticks_when_shared = joysticks.swap_joysticks_when_shared;

    SetJoysticksConfig(config);

    return true;
}

static nlohmann::json SaveJoysticks() {
    const JoysticksConfig config = GetJoysticksConfig();

    JoysticksJSON joysticks;
    for (uint8_t i = 0; i < NUM_BEEB_JOYSTICKS; ++i) {
        joysticks.device_names.push_back(config.device_names[i].c_str());
    }

    joysticks.swap_joysticks_when_shared = config.swap_joysticks_when_shared;

    return joysticks;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

static void LoadNVRAM2(const nlohmann::json &j_nvram, std::vector<uint8_t> *nvram, Messages *msg, const char *key) {
    (void)msg;

    nvram->clear();

    if (const nlohmann::json *j = GetValue(j_nvram, key)) {
        if (j->is_string()) {
            if (!GetDataFromHexString(nvram, j->get<std::string>())) {
                nvram->clear();
            }
        }
    }
}

static bool LoadNVRAM(const nlohmann::json &j_nvram, std::vector<uint8_t> *master_nvram, std::vector<uint8_t> *compact_nvram, Messages *msg) {
    LoadNVRAM2(j_nvram, master_nvram, msg, "Master");
    LoadNVRAM2(j_nvram, compact_nvram, msg, "MasterCompact");

    return true;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

static bool LoadTrace(const nlohmann::json &j_trace, Messages *msg) {
    TraceUISettings settings;

    if (!LoadTrace(&settings, j_trace, msg)) {
        return false;
    }

    SetDefaultTraceUISettings(settings);
    return true;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

bool LoadGlobalConfigNLohmannJSON(const std::string &path, Messages *msg) {
    // Special-case handling to accommodate old-style config files.
    std::vector<uint8_t> master_nvram, compact_nvram;

    nlohmann::json j_doc;
    if (LoadJSONFile2(&j_doc, path, msg, LoadFlag_MightNotExist)) {
        if (const nlohmann::json *j_globals = GetValue(j_doc, GLOBALS)) {
            LOGF(LOADSAVE, "Loading globals.\n");

            LoadJSON(&g_global_settings, *j_globals, nullptr);
        }

        if (const nlohmann::json *j_recent_paths = GetValue(j_doc, RECENT_PATHS)) {
            LOGF(LOADSAVE, "Loading recent paths.\n");

            if (!LoadRecentPaths(*j_recent_paths, msg)) {
                return false;
            }
        }

        if (const nlohmann::json *j_selector_dialog_persistent_data = GetValue(j_doc, SELECTOR_DIALOG_PERSISTENT_DATA)) {
            LOGF(LOADSAVE, "Loading selector dialog persistent data.\n");

            // Currently, don't fail. It's not important enough.
            LoadSelectorDialogPersistentData(*j_selector_dialog_persistent_data, nullptr);
        }

        if (const nlohmann::json *j_old_keymaps = GetValue(j_doc, OLD_KEYMAPS)) {
            LOGF(LOADSAVE, "Loading keymaps.\n");

            AddDefaultBeebKeymaps();

            if (!LoadKeymaps(*j_old_keymaps, OLD_KEYMAPS, msg)) {
                return false;
            }
        } else if (const nlohmann::json *j_new_keymaps = GetValue(j_doc, NEW_KEYMAPS)) {
            LOGF(LOADSAVE, "Loading keymaps.\n");

            // custom keymaps
            if (!LoadKeymaps(*j_new_keymaps, NEW_KEYMAPS, msg)) {
                return false;
            }
        }

        // need at least 1 keymap for loading the default keymap.
        EnsureDefaultBeebKeymapsAvailable();

        if (const nlohmann::json *j_shortcuts = GetValue(j_doc, SHORTCUTS)) {
            LOGF(LOADSAVE, "Loading keyboard shortcuts.\n");

            if (!LoadShortcuts(*j_shortcuts, msg)) {
                return false;
            }
        }

        if (const nlohmann::json *j_windows = GetValue(j_doc, WINDOWS)) {
            if (!LoadWindows(*j_windows, msg)) {
                return false;
            }
        }

        if (const nlohmann::json *j_old_configs = GetValue(j_doc, OLD_CONFIGS)) {
            LOGF(LOADSAVE, "Loading configs.\n");

            AddDefaultBeebConfigs(true);

            if (!LoadConfigs(*j_old_configs, OLD_CONFIGS, msg)) {
                return false;
            }
        } else if (const nlohmann::json *j_new_configs = GetValue(j_doc, NEW_CONFIGS)) {
            LOGF(LOADSAVE, "Loading configs.\n");

            if (!LoadConfigs(*j_new_configs, NEW_CONFIGS, msg)) {
                return false;
            }

            AddDefaultBeebConfigs(false);
        }

        if (const nlohmann::json *j_trace = GetValue(j_doc, TRACE)) {
            LOGF(LOADSAVE, "Loading trace.\n");

            if (!LoadTrace(*j_trace, msg)) {
                return false;
            }
        }

        if (const nlohmann::json *j_beeblink = GetValue(j_doc, BEEBLINK)) {
            LOGF(LOADSAVE, "Loading BeebLink.\n");

            if (!LoadBeebLink(*j_beeblink, msg)) {
                return false;
            }
        }

        if (const nlohmann::json *j_nvram = GetValue(j_doc, NVRAM)) {
            LOGF(LOADSAVE, "Loading old NVRAM.\n");

            if (!LoadNVRAM(*j_nvram, &master_nvram, &compact_nvram, msg)) {
                return false;
            }
        }

        if (const nlohmann::json *j_joysticks = GetValue(j_doc, JOYSTICKS)) {
            LOGF(LOADSAVE, "Loading joysticks.\n");

            if (!LoadJoysticks(*j_joysticks, msg)) {
                return false;
            }
        }
    }

    // The rest of the code assumes there's at least 1 config and 1 keymap - so
    // if either list ended up empty, populate it with the default set.
    EnsureDefaultBeebKeymapsAvailable();

    if (BeebWindows::GetNumConfigs() == 0) {
        AddDefaultBeebConfigs(true);
    }

    // Handle old-style NVRAM by propagating loaded Master/Compact NVRAM
    // settings.
    if (master_nvram.empty()) {
        master_nvram = GetDefaultMaster128NVRAM();
    }

    if (compact_nvram.empty()) {
        compact_nvram = GetDefaultMasterCompactNVRAM();
    }

    for (size_t i = 0; i < BeebWindows::GetNumConfigs(); ++i) {
        BeebConfig *config = BeebWindows::GetMutableConfigByIndex(i);

        if (config->nvram.empty()) {
            switch (config->type_id) {
            default:
                break;

            case BBCMicroTypeID_Master:
                config->nvram = master_nvram;
                break;

            case BBCMicroTypeID_MasterCompact:
                config->nvram = compact_nvram;
                break;
            }
        }
    }

    return true;
}

bool SaveGlobalConfigNLohmannJSON(const std::string &path, Messages *msg) {
    nlohmann::json j;

    j[GLOBALS] = g_global_settings;
    j[RECENT_PATHS] = SaveRecentPaths();
    j[SELECTOR_DIALOG_PERSISTENT_DATA] = SaveSelectorDialogPersistentData();
    j[NEW_KEYMAPS] = SaveKeymaps();
    j[SHORTCUTS] = SaveShortcuts();
    j[WINDOWS] = SaveWindows();
    j[TRACE] = SaveTrace();
    j[BEEBLINK] = SaveBeebLink();
    j[NEW_CONFIGS] = SaveConfigs();
    j[JOYSTICKS] = SaveJoysticks();

    if (!SaveJSONFile(j, path, msg)) {
        return false;
    }

    return true;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////
