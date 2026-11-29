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

#define KEY(NAME) static const std::string key_##NAME = #NAME;

// some bits I named wrongly...
KEY(filter_bbc);
KEY(auto_scale);
KEY(manual_scale);

// some annoying one-offs
KEY(keymap);
KEY(window_placement);
KEY(popup_persistent_data);

//
KEY(recent_paths);
//KEY(keymaps);
//KEY(new_keymaps);
KEY(type);
KEY(disc_interface);
KEY(trace);
KEY(windows);
KEY(keycode);
KEY(shortcuts);
KEY(globals);
KEY(beeblink);
KEY(nvram);
KEY(parasite);
KEY(parasite_os);
KEY(joysticks);
KEY(selector_dialog_persistent_data);

static const std::string key_old_keymaps = "keymaps";
static const std::string key_new_keymaps = "new_keymaps";

static const std::string key_old_configs = "configs";
static const std::string key_new_configs = "new_configs";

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

void LoadWindows(const nlohmann::json::object_t &j, Messages *msg) {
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
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

nlohmann::json::object_t SaveWindows() {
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

static void LoadRecentPaths(const std::map<std::string, RecentPathsEntryJSON> &paths_by_name) {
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
}

static std::map<std::string, RecentPathsEntryJSON> SaveRecentPaths() {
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
                j[key_keycode] = (int64_t)sdl_keycode;
            } else {
                j[key_keycode] = keycode_name;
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
        if (const nlohmann::json *j_keycode = GetValue(j, key_keycode)) {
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

static void LoadKeymaps(const nlohmann::json::array_t &j_keymaps, Messages *msg) {
    std::string exc_what;

    for (size_t keymap_idx = 0; keymap_idx < j_keymaps.size(); ++keymap_idx) {
        const nlohmann::json &j_keymap = j_keymaps[keymap_idx];

        KeymapJSON keymap_partial;
        if (!LoadJSON(&keymap_partial, j_keymap, &exc_what)) {
            msg->e.f("%s: %s[%zu]\n", exc_what.c_str(), key_new_keymaps.c_str(), keymap_idx);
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
}

static nlohmann::json::array_t SaveKeymaps() {
    nlohmann::json::array_t j_keymaps;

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

// (The data type for this is perhaps a bit much.)

static void LoadShortcuts(const std::map<std::string, std::map<std::string, std::vector<KeymapKeyJSON>>> &keys_by_cmd_by_window, Messages *msg) {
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
}

static std::map<std::string, std::map<std::string, std::vector<KeymapKeyJSON>>> SaveShortcuts() {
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

static void LoadBeebLink(const BeebLinkJSON &beeblink, Messages *msg) {
    BeebLinkHTTPHandler::SetServerURLs(beeblink.urls);
}

static BeebLinkJSON SaveBeebLink() {
    BeebLinkJSON beeblink;

    beeblink.urls = BeebLinkHTTPHandler::GetServerURLs();

    return beeblink;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

static bool LoadConfigs(const nlohmann::json::array_t &j_configs, Messages *msg) {
    std::string exc_what;

    for (size_t config_idx = 0; config_idx < j_configs.size(); ++config_idx) {
        const nlohmann::json &j_config = j_configs[config_idx];

        std::string json_path = strprintf("%s[%zu]", key_new_configs.c_str(), config_idx);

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

        if (!GetEnumValue(&config.type_id, j_config, key_type)) {
            // Assume this is actually a valid config, just not supported by
            // this version of b2. Note its JSON contents but do no more.
            config.SetJSONData(j_config);
        } else {
            std::string disc_interface_name;
            if (GetValue(&disc_interface_name, j_config, key_disc_interface)) {
                config.disc_interface = FindDiscInterfaceByConfigName(disc_interface_name.c_str());
                if (!config.disc_interface) {
                    msg->w.f("unknown disc interface: %s\n", disc_interface_name.c_str());
                }
            }

            bool parasite;
            if (GetValue(&parasite, j_config, key_parasite)) {
                if (parasite) {
                    config.parasite_type = BBCMicroParasiteType_MasterTurbo;
                } else {
                    config.parasite_type = BBCMicroParasiteType_None;
                }
            }

            if (const nlohmann::json *j_parasite_os = GetValue(j_config, key_parasite_os)) {
                BeebConfig::ROM parasite_os;
                if (!LoadJSON(&parasite_os, *j_parasite_os, &exc_what)) {
                    msg->w.f("%s: %s.%s\n", exc_what.c_str(), json_path.c_str(), key_parasite_os.c_str());
                    continue;
                }

                config.parasite_os_external_3MHz_65c02 = parasite_os;
                config.parasite_os_master_turbo = parasite_os;
            }

            std::string nvram_hex;
            if (GetValue(&nvram_hex, j_config, key_nvram)) {
                if (!GetDataFromHexString(&config.nvram, nvram_hex)) {
                    config.nvram.clear();
                }
            }
        }

        BeebWindows::AddConfig(std::move(config));
    }

    return true;
}

static nlohmann::json::array_t SaveConfigs() {
    nlohmann::json::array_t j_configs;

    for (size_t config_idx = 0; config_idx < BeebWindows::GetNumConfigs(); ++config_idx) {
        const BeebConfig *config = BeebWindows::GetConfigByIndex(config_idx);

        if (const nlohmann::json *j_data = config->GetJSONData()) {
            j_configs.push_back(*j_data);
        } else {
            nlohmann::json j_config = *config;

            j_config[key_type] = config->type_id;

            if (config->disc_interface) {
                j_config[key_disc_interface] = config->disc_interface->config_name;
            } else {
                j_config[key_disc_interface] = nullptr;
            }

            if (!config->nvram.empty()) {
                j_config[key_nvram] = GetHexStringFromData(config->nvram);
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

static void LoadJoysticks(const JoysticksJSON &joysticks, Messages *msg) {
    JoysticksConfig config;
    for (uint8_t i = 0; i < joysticks.device_names.size() && i < NUM_BEEB_JOYSTICKS; ++i) {
        config.device_names[i] = joysticks.device_names[i];
    }

    config.swap_joysticks_when_shared = joysticks.swap_joysticks_when_shared;

    SetJoysticksConfig(config);
}

static JoysticksJSON SaveJoysticks() {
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

static void LoadNVRAM(const nlohmann::json &j_nvram, std::vector<uint8_t> *master_nvram, std::vector<uint8_t> *compact_nvram, Messages *msg) {
    LoadNVRAM2(j_nvram, master_nvram, msg, "Master");
    LoadNVRAM2(j_nvram, compact_nvram, msg, "MasterCompact");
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

struct Config {
    GlobalSettings globals;
    std::map<std::string, RecentPathsEntryJSON> recent_paths;
    nlohmann::json selector_dialog_persistent_data;
    nlohmann::json::array_t new_keymaps;
    std::map<std::string, std::map<std::string, std::vector<KeymapKeyJSON>>> shortcuts;
    nlohmann::json::object_t windows;
    TraceUISettings trace;
    BeebLinkJSON beeblink;
    nlohmann::json::array_t new_configs;
    JoysticksJSON joysticks;
};
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(Config,
                                                globals,
                                                recent_paths,
                                                selector_dialog_persistent_data,
                                                new_keymaps,
                                                shortcuts,
                                                windows,
                                                trace,
                                                beeblink,
                                                new_configs,
                                                joysticks);

bool LoadGlobalConfigNLohmannJSON(const std::string &path, Messages *msg) {
    // Special-case handling to accommodate old-style config files.
    std::vector<uint8_t> master_nvram, compact_nvram;

    nlohmann::json j_config;
    if (LoadJSONFile2(&j_config, path, msg, LoadFlag_MightNotExist)) {

        std::string exc_what;
        Config config;
        if (LoadJSON(&config, j_config, &exc_what)) {
            g_global_settings = config.globals;

            LoadRecentPaths(config.recent_paths);

            LoadSelectorDialogPersistentData(config.selector_dialog_persistent_data, nullptr);

            LoadKeymaps(config.new_keymaps, msg);

            LoadShortcuts(config.shortcuts, msg);

            LoadWindows(config.windows, msg);

            LoadConfigs(config.new_configs, msg);

            AddDefaultBeebConfigs(false);

            SetDefaultTraceUISettings(config.trace);

            LoadBeebLink(config.beeblink, msg);

            if (const nlohmann::json *j_nvram = GetValue(j_config, key_nvram)) {
                LOGF(LOADSAVE, "Loading old NVRAM.\n");

                LoadNVRAM(*j_nvram, &master_nvram, &compact_nvram, msg);
            }

            LoadJoysticks(config.joysticks, msg);
        } else {
            msg->w.f("%s: %s\n", exc_what.c_str(), path.c_str());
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
    Config config;

    config.globals = g_global_settings;
    config.recent_paths = SaveRecentPaths();
    config.selector_dialog_persistent_data = SaveSelectorDialogPersistentData();
    config.new_keymaps = SaveKeymaps();
    config.shortcuts = SaveShortcuts();
    config.windows = SaveWindows();
    config.trace = GetDefaultTraceUISettings();
    config.beeblink = SaveBeebLink();
    config.new_configs = SaveConfigs();
    config.joysticks = SaveJoysticks();

    nlohmann::json j_config = config;
    if (!SaveJSONFile(j_config, path, msg)) {
        return false;
    }

    return true;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////
