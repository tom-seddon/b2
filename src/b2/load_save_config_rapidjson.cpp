#include <shared/system.h>
#include "json.h"
#include "load_save_config_rapidjson.h"
#include "load_save.h"
#include <include/rapidjson/rapidjson.h>
#include <include/rapidjson/document.h>
#include <include/rapidjson/writer.h>
#include <include/rapidjson/prettywriter.h>
#include "misc.h"
#include "native_ui.h"
#include <include/rapidjson/error/en.h>
#include "keys.h"
#include <SDL.h>
#include "BeebWindows.h"
#include <shared/log.h>
#include "Messages.h"
#include <shared/path.h>
#include <beeb/DiscInterface.h>
#include "TraceUI.h"
#include "BeebWindow.h"
#include "b2.h"
#include "BeebLinkHTTPHandler.h"
#include "joysticks.h"
#include <shared/file_io.h>
#include "commands.h"
#include "load_save_config_nlohmann_json.h"
#include <shared/strings.h>
#include <variant>

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

LOG_EXTERN(LOADSAVE);

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

// (sigh)
#define PRIsizetype "u"
CHECK_SIZEOF(rapidjson::SizeType, sizeof(unsigned));

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

template <class T>
using JSONWriter = rapidjson::PrettyWriter<T>;

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

// RapidJSON-friendly stream class that writes its output into a
// std::string.

class StringStream {
  public:
    typedef std::string::value_type Ch;

    StringStream(std::string *str);

    void Put(char c);
    void Flush();

  protected:
  private:
    std::string *m_str;
};

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

StringStream::StringStream(std::string *str)
    : m_str(str) {
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

void StringStream::Put(char c) {
    m_str->push_back(c);
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

void StringStream::Flush() {
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

static bool FindMember(rapidjson::Value *member, rapidjson::Value *object, const char *key, Messages *msg, bool (rapidjson::Value::*is_type_mfn)() const, const char *type_name) {
    rapidjson::Document::MemberIterator it = object->FindMember(key);
    if (it == object->MemberEnd()) {
        if (msg) {
            // It doesn't hurt to print this somewhere; it just
            // doesn't want to pop up as part of the UI.
            //
            //msg->w.f("%s not found: %s\n",type_name,key);
            LOGF(LOADSAVE, "%s not found: %s\n", type_name, key);
        }

        return false;
    }

    if (is_type_mfn) {
        if (!(it->value.*is_type_mfn)()) {
            if (msg) {
                msg->w.f("not %s: %s\n", type_name, key);
            }

            return false;
        }
    } else {
        ASSERT(!type_name);
    }

    *member = it->value;
    return true;
}

static bool FindMember(rapidjson::Value *arr, rapidjson::Value *src, const char *key, Messages *msg) {
    return FindMember(arr, src, key, msg, nullptr, nullptr);
}

static bool FindArrayMember(rapidjson::Value *arr, rapidjson::Value *src, const char *key, Messages *msg) {
    return FindMember(arr, src, key, msg, &rapidjson::Value::IsArray, "array");
}

static bool FindObjectMember(rapidjson::Value *obj, rapidjson::Value *src, const char *key, Messages *msg) {
    return FindMember(obj, src, key, msg, &rapidjson::Value::IsObject, "object");
}

static bool FindStringMember(std::string *value, rapidjson::Value *object, const char *key, Messages *msg) {
    rapidjson::Value tmp;
    if (!FindMember(&tmp, object, key, msg, &rapidjson::Value::IsString, "string")) {
        return false;
    }

    *value = tmp.GetString();
    return true;
}

static bool FindBoolMember(bool *value, rapidjson::Value *object, const char *key, Messages *msg) {
    rapidjson::Value tmp;
    if (!FindMember(&tmp, object, key, msg, &rapidjson::Value::IsBool, "bool")) {
        return false;
    }

    *value = tmp.GetBool();
    return true;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

template <class T>
static nlohmann::json SaveEnum(Enum<T> value) {
    static_assert(EnumTraits<T>::IS_SERIALIZABLE);
    const char *name = (*EnumTraits<T>::GET_NAME_FN)(value);
    if (name[0] != '?') {
        return name;
    } else {
        // Have to save something...
        return "?";
    }
}

template <class T>
static void SaveEnum(JSONWriter<StringStream> *writer, Enum<T> value) {
    static_assert(EnumTraits<T>::IS_SERIALIZABLE);
    const char *name = (*EnumTraits<T>::GET_NAME_FN)(value);
    if (name[0] != '?') {
        writer->String(name);
    } else {
        // Have to save something...
        writer->String("?");
    }
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

// To be suitable for use with this function, thie enum values must
// start from 0 and be contiguous.
template <class EnumType, class EnumBaseType>
static bool LoadEnum(EnumType *value, const std::string &str, const char *what, const char *(*get_name_fn)(EnumBaseType), Messages *msg) {
    static_assert(EnumTraits<EnumType>::IS_SERIALIZABLE);
    EnumBaseType i = 0;
    for (;;) {
        const char *name = (*get_name_fn)(i);
        if (name[0] == '?') {
            break;
        }

        if (str == name) {
            *value = (EnumType)i;
            return true;
        }

        ++i;
    }

    if (msg) {
        msg->e.f("unknown %s: %s\n", what, str.c_str());
    }

    return false;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

template <class EnumType, class EnumBaseType>
static bool FindEnumMember(EnumType *value, rapidjson::Value *object, const char *key, const char *what, const char *(*get_name_fn)(EnumBaseType), Messages *msg) {
    std::string str;
    if (!FindStringMember(&str, object, key, msg)) {
        return false;
    }

    if (!LoadEnum(value, str, what, get_name_fn, msg)) {
        return false;
    }

    return true;
}

template <class T>
static bool FindEnumMember(Enum<T> &value, rapidjson::Value *object, const char *key, const char *what, Messages *msg) {
    bool good = FindEnumMember(&value.value, object, key, what, EnumTraits<T>::GET_NAME_FN, msg);
    return good;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

static std::unique_ptr<rapidjson::Document> LoadDocument(
    std::vector<char> *data,
    Messages *msg) {
    std::unique_ptr<rapidjson::Document> doc = std::make_unique<rapidjson::Document>();

    doc->ParseInsitu(data->data());

    if (doc->HasParseError()) {
        msg->e.f("JSON error: +%zu: %s\n",
                 doc->GetErrorOffset(),
                 rapidjson::GetParseError_En(doc->GetParseError()));
        return nullptr;
    }

    return doc;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

struct WriterHelper {
    bool valid = true;
    std::function<void(void)> fun;

    WriterHelper(std::function<void(void)> fun_)
        : fun(fun_) {
    }

    WriterHelper(WriterHelper &&oth) noexcept
        : valid(oth.valid)
        , fun(oth.fun) {
        oth.valid = false;
    }

    ~WriterHelper() {
        if (this->valid) {
            this->fun();
        }
    }
};

template <class WriterType>
static WriterHelper DoWriter(WriterType *writer,
                             const char *name,
                             bool (WriterType::*begin_mfn)(),
                             bool (WriterType::*end_mfn)(rapidjson::SizeType)) {
    if (name) {
        writer->Key(name);
    }

    (writer->*begin_mfn)();

    return WriterHelper(
        [writer, end_mfn]() {
            (writer->*end_mfn)(0);
        });
}

template <class WriterType>
static WriterHelper ObjectWriter(WriterType *writer,
                                 const char *name = nullptr) {
    return DoWriter(writer, name, &WriterType::StartObject, &WriterType::EndObject);
}

template <class WriterType>
static WriterHelper ArrayWriter(WriterType *writer,
                                const char *name = nullptr) {
    return DoWriter(writer, name, &WriterType::StartArray, &WriterType::EndArray);
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

static const char RECENT_PATHS[] = "recent_paths";
static const char PATHS[] = "paths";
static const char OLD_KEYMAPS[] = "keymaps";
static const char NEW_KEYMAPS[] = "new_keymaps";
static const char KEYS[] = "keys";
static const char OLD_CONFIGS[] = "configs";
static const char NEW_CONFIGS[] = "new_configs";
static const char OS[] = "os";
static const char TYPE[] = "type";
static const char ROMS[] = "roms";
static const char WRITEABLE[] = "writeable";
static const char FILE_NAME[] = "file_name";
static const char NAME[] = "name";
static const char DISC_INTERFACE[] = "disc_interface";
static const char TRACE[] = "trace";
static const char WINDOWS[] = "windows";
static const char KEYSYMS[] = "keysyms";
static const char KEYCODE[] = "keycode";
static const char SHORTCUTS[] = "shortcuts";
static const char PREFER_SHORTCUTS[] = "prefer_shortcuts";
static const char GLOBALS[] = "globals";
static const char BEEBLINK[] = "beeblink";
static const char URLS[] = "urls";
static const char NVRAM[] = "nvram";
static const char STANDARD_ROM[] = "standard_rom";
static const char PARASITE[] = "parasite";
static const char PARASITE_OS[] = "parasite_os";
static const char PARASITE_OS_MASTER_TURBO[] = "parasite_os_master_turbo";
static const char PARASITE_OS_EXTERNAL_3MHZ_65C02[] = "parasite_os_external_3MHz_65c02";
static const char JOYSTICKS[] = "joysticks";
static const char DEVICE_NAMES[] = "device_names";
static const char SWAP_JOYSTICKS_WHEN_SHARED[] = "swap_joysticks_when_shared";
static const char SELECTOR_DIALOG_PERSISTENT_DATA[] = "selector_dialog_persistent_data";
static const char SHOW_BBC_KEYBOARD_UI[] = "show_bbc_keyboard_ui";
static const char SHOW_MASTER_KEYBOARD_UI[] = "show_master_keyboard_ui";
static const char SHOW_COMPACT_KEYBOARD_UI[] = "show_compact_keyboard_ui";
static const char SHOW_ELECTRON_KEYBOARD_UI[] = "show_electron_keyboard_ui";

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

// Some bits for handing JSON parts off to nlohmann::json. RapidJSON is fine and
// all but manually writing the deserialization/serialization code is a big
// pain.
//
// It'd be nice to move everything over to nlohmann::json, but the schema
// (insofar as there ever was one...) wasn't really designed (to the extent the
// term applies...) in such a way to make that easy. And the existing code is
// already written, including various bits for handling cross version config
// format changes to an extent. So the rapidjson stuff will probably remain as
// it is forever, with nlohmann::json bits tacked on.

static nlohmann::json LoadNLohmannJSON(const rapidjson::Value &value) {
    nlohmann::json j;

    if (value.IsArray()) {
        j = nlohmann::json::array_t{};
        for (rapidjson::SizeType i = 0; i < value.Size(); ++i) {
            j.push_back(LoadNLohmannJSON(value[i]));
        }
    } else if (value.IsObject()) {
        j = nlohmann::json::object_t{};
        for (rapidjson::Value::ConstMemberIterator it = value.MemberBegin(); it != value.MemberEnd(); ++it) {
            const char *key = it->name.GetString();
            if (!key) {
                // Is this even possible???
            } else {
                j[key] = LoadNLohmannJSON(it->value);
            }
        }
    } else if (value.IsBool()) {
        j = value.GetBool();
    } else if (value.IsDouble()) {
        j = value.GetDouble();
    } else if (value.IsUint64()) {
        j = value.GetUint64();
    } else if (value.IsInt64()) {
        j = value.GetInt64();
    } else if (value.IsString()) {
        j = value.GetString();
    }

    return j;
}

static void SaveNLohmannJSON(JSONWriter<StringStream> *writer, const nlohmann::json &j);

static void SaveNLohmannJSONObjectContents(JSONWriter<StringStream> *writer, const nlohmann::json &j) {
    ASSERT(j.is_object());

    for (nlohmann::json::const_iterator it = j.begin(); it != j.end(); ++it) {
        writer->Key(it.key().c_str());
        SaveNLohmannJSON(writer, it.value());
    }
}

static void SaveNLohmannJSON(JSONWriter<StringStream> *writer, const nlohmann::json &j) {
    if (j.is_array()) {
        writer->StartArray();
        for (size_t i = 0; i < j.size(); ++i) {
            SaveNLohmannJSON(writer, j[i]);
        }
        writer->EndArray();
    } else if (j.is_object()) {
        writer->StartObject();
        SaveNLohmannJSONObjectContents(writer, j);
        writer->EndObject();
    } else if (j.is_boolean()) {
        writer->Bool(j.template get<bool>());
    } else if (j.is_number_float()) {
        writer->Double(j.template get<double>());
    } else if (j.is_number_unsigned()) {
        writer->Uint64(j.template get<uint64_t>());
    } else if (j.is_number_integer()) {
        writer->Int64(j.template get<int64_t>());
    } else if (j.is_string()) {
        writer->String(j.template get<std::string>().c_str());
    } else if (j.is_null()) {
        writer->Null();
    } else {
        // ...
        writer->Null();
    }
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

static const nlohmann::json *GetValue(const nlohmann::json &object, const char *key) {
    nlohmann::json::const_iterator it = object.find(key);
    if (it == object.end()) {
        return nullptr;
    }

    return &it.value();
}

template <class T>
static bool GetValuePtr(const T **value_ptr, const nlohmann::json &object, const char *key) {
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
static bool GetValue(T *value_ptr, const nlohmann::json &object, const char *key) {
    const T *tmp_value_ptr;
    if (!GetValuePtr(&tmp_value_ptr, object, key)) {
        return false;
    }

    *value_ptr = *tmp_value_ptr;
    return true;
}

template <class T>
static bool GetEnumValue(T *value_ptr, const nlohmann::json &object, const char *key) {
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

static bool LoadKeycodeFromObject(uint32_t *keycode, const nlohmann::json &j_keycode, Messages *msg, const char *name_fmt, ...) {
    if (!j_keycode.is_object()) {
        msg->e.f("not an object: ");

        va_list v;
        va_start(v, name_fmt);
        msg->e.v(name_fmt, v);
        va_end(v);

        msg->e.f("\n");
        return false;
    }

    const nlohmann::json *j_keycode_name = GetValue(j_keycode, KEYCODE);
    if (!j_keycode_name) {
        *keycode = 0;
        return true;
    }

    if (j_keycode_name->is_number()) {
        *keycode = j_keycode_name->get<uint32_t>();
    } else if (j_keycode_name->is_string()) {
        const std::string *keycode_name = j_keycode_name->get_ptr<const std::string *>();
        *keycode = (uint32_t)SDL_GetKeyFromName(keycode_name->c_str());
        if (*keycode == 0) {
            msg->w.f("unknown keycode: %s\n", keycode_name->c_str());
            return false;
        }
    } else {
        msg->w.f("keycode not number/string\n");
        return false;
    }

    for (uint32_t mask = PCKeyModifier_Begin; mask != PCKeyModifier_End; mask <<= 1) {
        bool value;
        if (GetValue(&value, j_keycode, GetPCKeyModifierEnumName(mask))) {
            if (value) {
                *keycode |= mask;
            }
        }
    }

    return true;
}

static bool LoadKeycodeFromObject(uint32_t *keycode, rapidjson::Value *keycode_json, Messages *msg, const char *name_fmt, ...) {
    if (!keycode_json->IsObject()) {
        msg->e.f("not an object: ");

        va_list v;
        va_start(v, name_fmt);
        msg->e.v(name_fmt, v);
        va_end(v);

        msg->e.f("\n");
        return false;
    }

    std::string keycode_name;
    if (!FindStringMember(&keycode_name, keycode_json, KEYCODE, nullptr)) {
        *keycode = 0;
        return true;
    }

    *keycode = (uint32_t)SDL_GetKeyFromName(keycode_name.c_str());
    if (*keycode == 0) {
        msg->w.f("unknown keycode: %s\n", keycode_name.c_str());
        return false;
    }

    for (uint32_t mask = PCKeyModifier_Begin; mask != PCKeyModifier_End; mask <<= 1) {
        bool value;
        if (FindBoolMember(&value, keycode_json, GetPCKeyModifierEnumName(mask), nullptr)) {
            if (value) {
                *keycode |= mask;
            }
        }
    }

    return true;
}

static nlohmann::json SaveKeycodeObject(uint32_t keycode) {
    nlohmann::json j_keycode = nlohmann::json::object();

    if ((keycode & ~PCKeyModifier_All) != 0) {
        for (uint32_t mask = PCKeyModifier_Begin; mask != PCKeyModifier_End; mask <<= 1) {
            if (keycode & mask) {
                j_keycode[GetPCKeyModifierEnumName(mask)] = true;
            }
        }

        uint32_t sdl_keycode = keycode & ~PCKeyModifier_All;
        const char *keycode_name = SDL_GetKeyName((SDL_Keycode)sdl_keycode);
        if (strlen(keycode_name) == 0) {
            j_keycode[KEYCODE] = (int64_t)sdl_keycode;
        } else {
            j_keycode[KEYCODE] = keycode_name;
        }
    }

    return j_keycode;
}

static void SaveKeycodeObject(JSONWriter<StringStream> *writer, uint32_t keycode) {
    auto keycode_json = ObjectWriter(writer);

    if ((keycode & ~PCKeyModifier_All) != 0) {
        for (uint32_t mask = PCKeyModifier_Begin; mask != PCKeyModifier_End; mask <<= 1) {
            if (keycode & mask) {
                writer->Key(GetPCKeyModifierEnumName(mask));
                writer->Bool(true);
            }
        }

        writer->Key(KEYCODE);

        uint32_t sdl_keycode = keycode & ~PCKeyModifier_All;
        const char *keycode_name = SDL_GetKeyName((SDL_Keycode)sdl_keycode);
        if (strlen(keycode_name) == 0) {
            writer->Int64((int64_t)sdl_keycode);
        } else {
            writer->String(keycode_name);
        }
    }
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

static void AddDefaultBeebKeymaps() {
    for (size_t i = 0; i < GetNumDefaultBeebKeymaps(); ++i) {
        BeebWindows::AddBeebKeymap(*GetDefaultBeebKeymapByIndex(i));
    }
}

static void AddDefaultBeebConfigs(bool force) {
    const uint32_t old_features_seen = g_global_settings.feature_flags;
    uint32_t new_features_seen = old_features_seen;

    for (size_t i = 0; i < GetNumDefaultBeebConfigs(); ++i) {
        const BeebConfig *config = GetDefaultBeebConfigByIndex(i);
        if (force || config->feature_flags != 0) {
            if (force || (old_features_seen & config->feature_flags) == 0) {
                BeebWindows::AddConfig(*config);
                new_features_seen |= config->feature_flags;
            }
        }
    }

    g_global_settings.feature_flags = new_features_seen;
}

static void EnsureDefaultBeebKeymapsAvailable() {
    if (BeebWindows::GetNumBeebKeymaps() == 0) {
        AddDefaultBeebKeymaps();
    }
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

static bool LoadGlobals(const nlohmann::json &j_globals, Messages *msg) {
    (void)msg;

    LoadJSON(&g_global_settings, j_globals, nullptr);

    return true;
}

static bool LoadGlobals(rapidjson::Value *globals,
                        Messages *msg) {
    (void)msg;

    nlohmann::json j = LoadNLohmannJSON(*globals);

    LoadJSON(&g_global_settings, j, nullptr);

    return true;
}

static nlohmann::json SaveGlobals() {
    return g_global_settings;
}

static void SaveGlobals(JSONWriter<StringStream> *writer) {
    auto globals_json = ObjectWriter(writer, GLOBALS);
    {
        SaveNLohmannJSONObjectContents(writer, nlohmann::json(g_global_settings));
    }
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

struct RecentPathsJSON {
    std::vector<std::string> paths;
};
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(RecentPathsJSON, paths);

static bool LoadRecentPaths(const nlohmann::json &j_recent_paths, Messages *msg) {
    const std::vector<RecentPaths *> *all_paths = GetAllRecentPaths();

    if (j_recent_paths.is_null()) {
        return true;
    }

    if (!j_recent_paths.is_object()) {
        msg->e.f("not an object: %s\n", RECENT_PATHS);
        return false;
    }

    for (auto &kv : j_recent_paths.items()) {
        const std::string &name = kv.key();

        LOGF(LOADSAVE, "Loading recent paths for: %s\n", name.c_str());

        RecentPaths *found_paths = nullptr;
        for (RecentPaths *paths : *all_paths) {
            if (paths->name == name) {
                found_paths = paths;
                break;
            }
        }

        if (!found_paths) {
            // stale data from some old arrangement - just ignore.
            continue;
        }

        RecentPathsJSON paths;

        std::string exc_what;
        if (!LoadJSON(&paths, kv.value(), &exc_what)) {
            msg->e.f("failed to load %s.%s: %s\n", RECENT_PATHS, name.c_str(), exc_what.c_str());
            return false;
        }

        found_paths->SetPaths(std::move(paths.paths));
    }

    return true;
}

static bool LoadRecentPaths(rapidjson::Value *recent_paths,
                            Messages *msg) {
    const std::vector<RecentPaths *> *all_paths = GetAllRecentPaths();

    for (rapidjson::Value::MemberIterator it = recent_paths->MemberBegin();
         it != recent_paths->MemberEnd();
         ++it) {
        std::string name = it->name.GetString();

        LOGF(LOADSAVE, "Loading recent paths for: %s\n", name.c_str());

        RecentPaths *found_paths = nullptr;
        for (RecentPaths *paths : *all_paths) {
            if (paths->name == name) {
                found_paths = paths;
                break;
            }
        }

        if (!found_paths) {
            continue;
        }

        rapidjson::Value paths;
        if (!FindArrayMember(&paths, &it->value, PATHS, nullptr)) {
            LOGF(LOADSAVE, "(no data found.)\n");
            return false;
        }

        found_paths->Clear();

        for (rapidjson::SizeType json_index = 0; json_index < paths.Size(); ++json_index) {
            rapidjson::SizeType i = paths.Size() - 1 - json_index;

            if (!paths[i].IsString()) {
                msg->e.f("not a string: %s.%s.paths[%u]\n",
                         RECENT_PATHS, name.c_str(), i);
                return false;
            }

            LOGF(LOADSAVE, "    %" PRIsizetype ". %s\n", i, paths[i].GetString());
            found_paths->AddPath(paths[i].GetString());
        }
    }

    return true;
}

static nlohmann::json SaveRecentPaths() {
    nlohmann::json j_recent_paths = nlohmann::json::object();

    const std::vector<RecentPaths *> *all_paths = GetAllRecentPaths();

    for (const RecentPaths *paths : *all_paths) {
        if (paths->GetNumPaths() > 0) {
            RecentPathsJSON recent_paths;

            recent_paths.paths = paths->GetPaths();

            j_recent_paths[paths->name] = recent_paths;
        }
    }

    return j_recent_paths;
}

static void SaveRecentPaths(JSONWriter<StringStream> *writer) {
    auto recent_paths_json = ObjectWriter(writer, RECENT_PATHS);

    const std::vector<RecentPaths *> *all_paths = GetAllRecentPaths();

    for (const RecentPaths *paths : *all_paths) {
        if (paths->GetNumPaths() > 0) {
            auto tag_json = ObjectWriter(writer, paths->name.c_str());

            auto paths_json = ArrayWriter(writer, PATHS);

            for (size_t path_index = 0; path_index < paths->GetNumPaths(); ++path_index) {
                const std::string &path = paths->GetPathByIndex(path_index);
                writer->String(path.c_str());
            }
        }
    }
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

static bool LoadSelectorDialogPersistentData(rapidjson::Value *selector_dialog_persistent_data_json, Messages *msg) {
    (void)msg;

    nlohmann::json j = LoadNLohmannJSON(*selector_dialog_persistent_data_json);
    LoadSelectorDialogPersistentData(j, nullptr);

    // Don't (currently?) fail. It isn't important enough.
    return true;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

static void SaveSelectorDialogPersistentData(JSONWriter<StringStream> *writer) {
    nlohmann::json j = SaveSelectorDialogPersistentData();

    writer->Key(SELECTOR_DIALOG_PERSISTENT_DATA);
    SaveNLohmannJSON(writer, j);
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

struct KeymapKeyJSON {
    std::optional<SDL_Scancode> scancode;
    std::optional<uint32_t> keycode;
};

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

static bool LoadKeymaps(const nlohmann::json &j_keymaps, const char *keymaps_name, Messages *msg) {
    if (!j_keymaps.is_array()) {
        msg->e.f("not an array: %s\n", keymaps_name);
        return false;
    }

    std::string exc_what;

    for (size_t keymap_idx = 0; keymap_idx < j_keymaps.size(); ++keymap_idx) {
        const nlohmann::json &j_keymap = j_keymaps[keymap_idx];

        KeymapJSON keymap_partial;
        if (!LoadJSON(&keymap_partial, j_keymap, &exc_what)) {
            msg->e.f("%s: %s[%zu]\n", exc_what.c_str(), keymaps_name, keymap_idx);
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

static bool LoadKeymaps(rapidjson::Value *keymaps_json, const char *keymaps_name, Messages *msg) {
    for (rapidjson::SizeType keymap_idx = 0; keymap_idx < keymaps_json->Size(); ++keymap_idx) {
        rapidjson::Value *keymap_json = &(*keymaps_json)[keymap_idx];

        if (!keymap_json->IsObject()) {
            msg->e.f("not an object: %s[%" PRIsizetype "]\n",
                     keymaps_name, keymap_idx);
            continue;
        }

        std::string keymap_name;
        if (!FindStringMember(&keymap_name, keymap_json, NAME, msg)) {
            continue;
        }

        rapidjson::Value keys_json;
        if (!FindObjectMember(&keys_json, keymap_json, KEYS, msg)) {
            LOGF(LOADSAVE, "(no data found.)\n");
            return false;
        }

        bool keysyms;
        if (!FindBoolMember(&keysyms, keymap_json, KEYSYMS, msg)) {
            return false;
        }

        BeebKeymap keymap(keymap_name, keysyms);
        if (keysyms) {
            for (rapidjson::Value::MemberIterator keys_it = keys_json.MemberBegin();
                 keys_it != keys_json.MemberEnd();
                 ++keys_it) {
                const char *beeb_sym_name = keys_it->name.GetString();
                BeebKeySym beeb_sym = GetBeebKeySymByName(beeb_sym_name);
                if (beeb_sym < 0) {
                    msg->w.f("unknown BBC keysym: %s\n", beeb_sym_name);
                    continue;
                }

                if (!keys_it->value.IsArray()) {
                    msg->e.f("not an array: %s.%s.keys.%s\n",
                             KEYS, keymap_name.c_str(), beeb_sym_name);
                    continue;
                }

                for (rapidjson::SizeType i = 0; i < keys_it->value.Size(); ++i) {
                    uint32_t keycode;
                    if (!LoadKeycodeFromObject(&keycode, &keys_it->value[i], msg, "%s.%s.keys[%" PRIsizetype "]", KEYS, keymap_name.c_str(), i)) {
                        continue;
                    }

                    keymap.SetMapping(keycode, (int8_t)beeb_sym, true);
                }
            }
        } else {
            for (rapidjson::Value::MemberIterator keys_it = keys_json.MemberBegin();
                 keys_it != keys_json.MemberEnd();
                 ++keys_it) {
                LOGF(LOADSAVE, "    Loading scancodes for: %s\n", keys_it->name.GetString());
                const char *beeb_key_name = keys_it->name.GetString();
                BeebKey beeb_key = GetBeebKeyByName(beeb_key_name);
                if (beeb_key < 0) {
                    msg->w.f("unknown BBC key: %s\n", beeb_key_name);
                    continue;
                }

                if (!keys_it->value.IsArray()) {
                    msg->e.f("not an array: %s.%s.keys.%s\n",
                             KEYS, keymap_name.c_str(), beeb_key_name);
                    continue;
                }

                for (rapidjson::SizeType i = 0; i < keys_it->value.Size(); ++i) {
                    if (keys_it->value[i].IsNumber()) {
                        uint32_t scancode = (uint32_t)keys_it->value[i].GetInt64();
                        keymap.SetMapping(scancode, (int8_t)beeb_key, true);
                    } else if (keys_it->value[i].IsString()) {
                        const char *scancode_name = keys_it->value[i].GetString();
                        uint32_t scancode = SDL_GetScancodeFromName(scancode_name);
                        if (scancode == SDL_SCANCODE_UNKNOWN) {
                            msg->w.f("unknown scancode: %s\n",
                                     scancode_name);
                        } else {
                            keymap.SetMapping(scancode, (int8_t)beeb_key, true);
                        }
                    } else {
                        msg->e.f("not number/string: %s.%s.keys.%s[%" PRIsizetype "]\n",
                                 KEYS, keymap_name.c_str(), beeb_key_name, i);
                        continue;
                    }
                }
            }
        }

        bool prefer_shortcuts;
        if (FindBoolMember(&prefer_shortcuts, keymap_json, PREFER_SHORTCUTS, nullptr)) {
            keymap.SetPreferShortcuts(prefer_shortcuts);
        }

        FindBoolMember(&keymap.show_bbc_keyboard_ui, keymap_json, SHOW_BBC_KEYBOARD_UI, nullptr);
        FindBoolMember(&keymap.show_master_keyboard_ui, keymap_json, SHOW_MASTER_KEYBOARD_UI, nullptr);
        FindBoolMember(&keymap.show_compact_keyboard_ui, keymap_json, SHOW_COMPACT_KEYBOARD_UI, nullptr);
        FindBoolMember(&keymap.show_electron_keyboard_ui, keymap_json, SHOW_ELECTRON_KEYBOARD_UI, nullptr);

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

static void SaveKeymaps(JSONWriter<StringStream> *writer) {
    auto keymaps_json = ArrayWriter(writer, NEW_KEYMAPS);

    for (size_t i = 0; i < BeebWindows::GetNumBeebKeymaps(); ++i) {
        const BeebKeymap *keymap = BeebWindows::GetBeebKeymapByIndex(i);
        auto keymap_json = ObjectWriter(writer);

        writer->Key(NAME);
        writer->String(keymap->GetName().c_str());

        writer->Key(KEYSYMS);
        writer->Bool(keymap->IsKeySymMap());

        writer->Key(PREFER_SHORTCUTS);
        writer->Bool(keymap->GetPreferShortcuts());

        writer->Key(SHOW_BBC_KEYBOARD_UI);
        writer->Bool(keymap->show_bbc_keyboard_ui);

        writer->Key(SHOW_MASTER_KEYBOARD_UI);
        writer->Bool(keymap->show_master_keyboard_ui);

        writer->Key(SHOW_COMPACT_KEYBOARD_UI);
        writer->Bool(keymap->show_compact_keyboard_ui);

        writer->Key(SHOW_ELECTRON_KEYBOARD_UI);
        writer->Bool(keymap->show_electron_keyboard_ui);

        auto keys_json = ObjectWriter(writer, KEYS);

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

                auto key_json = ArrayWriter(writer, beeb_sym_name);

                for (const uint32_t *keycode = keycodes; *keycode != 0; ++keycode) {
                    SaveKeycodeObject(writer, *keycode);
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

                auto key_json = ArrayWriter(writer, beeb_key_name);

                for (const uint32_t *scancode = pc_keys;
                     *scancode != 0;
                     ++scancode) {
                    const char *scancode_name = SDL_GetScancodeName((SDL_Scancode)*scancode);
                    if (strlen(scancode_name) == 0) {
                        writer->Int64((int64_t)*scancode);
                    } else {
                        writer->String(scancode_name);
                    }
                }
            }
        }
    }
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

static bool LoadShortcuts(const nlohmann::json &j_shortcuts, Messages *msg) {
    if (!j_shortcuts.is_object()) {
        msg->e.f("not an object: %s\n", SHORTCUTS);
        return false;
    }

    for (nlohmann::json::const_iterator table_it = j_shortcuts.begin(); table_it != j_shortcuts.end(); ++table_it) {
        const std::string &table_name = table_it.key();
        // TODO: bleargh. Should be storing these by name, not display text!
        CommandTable2 *table2 = FindCommandTable2ByDisplayText(table_name);
        if (!table2) {
            msg->w.f("unknown command table: %s\n", table_name.c_str());
            continue;
        }

        const nlohmann::json &table_value = table_it.value();
        if (!table_value.is_object()) {
            msg->e.f("not an object: %s.%s\n", SHORTCUTS, table_name.c_str());
            return false;
        }

        for (nlohmann::json::const_iterator command_it = table_value.begin(); command_it != table_value.end(); ++command_it) {
            const std::string &command_name = command_it.key();
            Command2 *command2 = table2->FindCommandByName(command_name);
            if (!command2) {
                msg->w.f("unknown %s command: %s\n", table_name.c_str(), command_name.c_str());
                continue;
            }

            const nlohmann::json &command_value = command_it.value();
            if (!command_value.is_array()) {
                msg->w.f("not an array: %s.%s.%s\n", SHORTCUTS, table_name.c_str(), command_name.c_str());
                continue;
            }

            table2->ClearMappingsByCommand(command2);

            for (size_t i = 0; i < command_value.size(); ++i) {
                uint32_t keycode;
                if (!LoadKeycodeFromObject(&keycode, command_value[i], msg, "%s.%s.%s[%zu]", SHORTCUTS, table_name.c_str(), command_name.c_str(), i)) {
                    continue;
                }

                table2->AddMapping(keycode, command2);
            }
        }
    }

    return true;
}

static bool LoadShortcuts(rapidjson::Value *shortcuts_json, Messages *msg) {
    for (rapidjson::Value::MemberIterator table_it = shortcuts_json->MemberBegin();
         table_it != shortcuts_json->MemberEnd();
         ++table_it) {

        // TODO: bleargh. Should be storing these by name, not display text!
        CommandTable2 *table2 = FindCommandTable2ByDisplayText(table_it->name.GetString());

        if (!table2) {
            msg->w.f("unknown command table: %s\n", table_it->name.GetString());
            continue;
        }

        if (!table_it->value.IsObject()) {
            msg->e.f("not an object: %s.%s\n",
                     SHORTCUTS, table_it->name.GetString());
            continue;
        }

        for (rapidjson::Value::MemberIterator command_it = table_it->value.MemberBegin();
             command_it != table_it->value.MemberEnd();
             ++command_it) {

            Command2 *command2 = table2->FindCommandByName(command_it->name.GetString());
            if (!command2) {
                msg->w.f("unknown %s command: %s\n", table_it->name.GetString(), command_it->name.GetString());
                continue;
            }

            if (!command_it->value.IsArray()) {
                msg->e.f("not an array: %s.%s.%s\n",
                         SHORTCUTS, table_it->name.GetString(), command_it->name.GetString());
                continue;
            }

            table2->ClearMappingsByCommand(command2);

            for (rapidjson::SizeType i = 0; i < command_it->value.Size(); ++i) {
                uint32_t keycode;
                if (!LoadKeycodeFromObject(&keycode, &command_it->value[i], msg,
                                           "%s.%s.%s[%" PRIsizetype "]", SHORTCUTS, table_it->name.GetString(), command_it->name.GetString(), i)) {
                    continue;
                }

                table2->AddMapping(keycode, command2);
            }
        }
    }

    return true;
}

static nlohmann::json SaveShortcuts() {
    nlohmann::json j_shortcuts;

    ForEachCommandTable2([&j_shortcuts](CommandTable2 *table) -> void {
        nlohmann::json *j_commands = &(j_shortcuts[table->GetDisplayText()] = nlohmann::json::object());

        table->ForEachCommand([table, j_commands](Command2 *command) -> void {
            bool are_defaults;
            if (const std::vector<uint32_t> *pc_keys = table->GetPCKeysForCommand(&are_defaults, command)) {
                if (!are_defaults) {
                    nlohmann::json *j_keys = &((*j_commands)[command->GetName()] = nlohmann::json::array());

                    for (uint32_t pc_key : *pc_keys) {
                        j_keys->push_back(SaveKeycodeObject(pc_key));
                    }
                }
            }
        });
    });

    return j_shortcuts;
}

static void SaveShortcuts(JSONWriter<StringStream> *writer) {
    auto shortcuts_json = ObjectWriter(writer, SHORTCUTS);

    ForEachCommandTable2([writer](CommandTable2 *table) {
        auto commands_json = ObjectWriter(writer, table->GetDisplayText().c_str());

        table->ForEachCommand([table, writer](Command2 *command) {
            bool are_defaults;
            if (const std::vector<uint32_t> *pc_keys = table->GetPCKeysForCommand(&are_defaults, command)) {
                if (!are_defaults) {
                    auto command_json = ArrayWriter(writer, command->GetName().c_str());

                    for (uint32_t pc_key : *pc_keys) {
                        SaveKeycodeObject(writer, pc_key);
                    }
                }
            }
        });
    });
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

static void SetROMDefaults(bool *writeable, ROMType *type) {
    if (writeable) {
        *writeable = false;
    }

    if (type) {
        *type = ROMType_16KB;
    }
}

static bool LoadROM(const nlohmann::json &j_rom, BeebConfig::ROM *rom, bool *writeable, ROMType *type, const std::string &json_path, Messages *msg) {
    if (j_rom.is_null()) {
        rom->file_name.clear();
        rom->standard_rom = nullptr;
        SetROMDefaults(writeable, type);

        return true;
    } else if (j_rom.is_string()) {
        // legacy format - as previously used for OS.
        rom->file_name = j_rom.get<std::string>();

        // it might actually be a standard ROM, but...
        rom->standard_rom = nullptr;

        SetROMDefaults(writeable, type);

        return true;
    } else if (j_rom.is_object()) {
        rom->standard_rom = nullptr;
        rom->file_name.clear();

        StandardROM standard_rom;
        if (GetEnumValue(&standard_rom, j_rom, STANDARD_ROM)) {
            rom->standard_rom = FindBeebROM(standard_rom);
        } else if (GetValue(&rom->file_name, j_rom, FILE_NAME)) {
            // ...
        }

        SetROMDefaults(writeable, type);

        if (writeable) {
            GetValue(writeable, j_rom, WRITEABLE);
        }

        if (type) {
            GetEnumValue(type, j_rom, TYPE);
        }

        return true;
    } else {
        if (msg) {
            msg->w.f("not object, string or null: %s\n", json_path.c_str());
        }

        return false;
    }
}

static bool LoadROM(rapidjson::Value *rom_json,
                    BeebConfig::ROM *rom,
                    bool *writeable,
                    ROMType *type,
                    const std::string &json_path,
                    Messages *msg) {
    if (rom_json->IsNull()) {
        rom->file_name.clear();
        rom->standard_rom = nullptr;
        SetROMDefaults(writeable, type);

        return true;
    } else if (rom_json->IsString()) {
        // legacy format - as previously used for OS.
        rom->file_name = rom_json->GetString();

        // it might actually be a standard ROM, but...
        rom->standard_rom = nullptr;

        SetROMDefaults(writeable, type);

        return true;
    } else if (rom_json->IsObject()) {
        rom->standard_rom = nullptr;
        rom->file_name.clear();

        StandardROM standard_rom;
        if (FindEnumMember(&standard_rom, rom_json, STANDARD_ROM, "StandardROM", &GetStandardROMEnumName, msg)) {
            rom->standard_rom = FindBeebROM(standard_rom);
        } else if (FindStringMember(&rom->file_name, rom_json, FILE_NAME, msg)) {
            // ...
        }

        SetROMDefaults(writeable, type);

        if (writeable) {
            FindBoolMember(writeable, rom_json, WRITEABLE, msg);
        }

        if (type) {
            FindEnumMember(type, rom_json, TYPE, "ROM type", &GetROMTypeEnumName, msg);
        }

        return true;
    } else {
        if (msg) {
            msg->w.f("not object or null: %s\n", json_path.c_str());
        }
        return false;
    }
}

static nlohmann::json SaveROM(const BeebConfig::ROM &rom, const bool *writeable_, const ROMType *type_) {
    bool writeable = writeable_ && *writeable_;
    ROMType type = type_ ? *type_ : ROMType_16KB;

    if (!writeable && !rom.standard_rom && rom.file_name.empty()) {
        return nullptr;
    }

    nlohmann::json j_rom = nlohmann::json::object();

    if (writeable) {
        j_rom[WRITEABLE] = true;
    }

    if (rom.standard_rom) {
        j_rom[STANDARD_ROM] = SaveEnum(Enum<StandardROM>{rom.standard_rom->rom});
    } else {
        if (!rom.file_name.empty()) {
            j_rom[FILE_NAME] = rom.file_name;
            j_rom[TYPE] = SaveEnum(Enum<ROMType>{type});
        }
    }

    return j_rom;
}

static void SaveROM(JSONWriter<StringStream> *writer,
                    const BeebConfig::ROM &rom,
                    const bool *writeable_,
                    const ROMType *type_) {
    bool writeable = writeable_ && *writeable_;
    ROMType type = type_ ? *type_ : ROMType_16KB;

    if (!writeable && !rom.standard_rom && rom.file_name.empty()) {
        writer->Null();
    } else {
        auto rom_json = ObjectWriter(writer);

        if (writeable) {
            writer->Key(WRITEABLE);
            writer->Bool(true);
        }

        if (rom.standard_rom) {
            writer->Key(STANDARD_ROM);
            SaveEnum(writer, Enum<StandardROM>{rom.standard_rom->rom});
        } else {
            if (!rom.file_name.empty()) {
                writer->Key(FILE_NAME);
                writer->String(rom.file_name.c_str());

                writer->Key(TYPE);
                SaveEnum(writer, Enum<ROMType>{type});
            }
        }
    }
}

static bool LoadROM(const nlohmann::json &j_rom, BeebConfig::SidewaysROM *rom, const std::string &json_path, Messages *msg) {
    return LoadROM(j_rom, rom, &rom->writeable, &rom->type, json_path, msg);
}

static bool LoadROM(rapidjson::Value *rom_json,
                    BeebConfig::SidewaysROM *rom,
                    const std::string &json_path,
                    Messages *msg) {
    return LoadROM(rom_json, rom, &rom->writeable, &rom->type, json_path, msg);
}

static nlohmann::json SaveROM(const BeebConfig::SidewaysROM &rom) {
    return SaveROM(rom, &rom.writeable, &rom.type);
}

static void SaveROM(JSONWriter<StringStream> *writer, const BeebConfig::SidewaysROM &rom) {
    SaveROM(writer, rom, &rom.writeable, &rom.type);
}

static bool LoadROM(const nlohmann::json &j_rom, BeebConfig::ROM *rom, const std::string &json_path, Messages *msg) {
    return LoadROM(j_rom, rom, nullptr, nullptr, json_path, msg);
}

static bool LoadROM(rapidjson::Value *rom_json,
                    BeebConfig::ROM *rom,
                    const std::string &json_path,
                    Messages *msg) {
    return LoadROM(rom_json, rom, nullptr, nullptr, json_path, msg);
}

static nlohmann::json SaveROM(const BeebConfig::ROM &rom) {
    return SaveROM(rom, nullptr, nullptr);
}

static void SaveROM(JSONWriter<StringStream> *writer, const BeebConfig::ROM &rom) {
    SaveROM(writer, rom, nullptr, nullptr);
}

static bool LoadConfigs(const nlohmann::json &j_configs, const char *configs_path, Messages *msg) {
    std::string exc_what;

    if (!j_configs.is_array()) {
        msg->e.f("not an array: %s\n", configs_path);
        return false;
    }

    for (size_t config_idx = 0; config_idx < j_configs.size(); ++config_idx) {
        const nlohmann::json &j_config = j_configs[config_idx];

        std::string json_path = strprintf("%s[%zu]", configs_path, config_idx);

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

        if (const nlohmann::json *j_os = GetValue(j_config, OS)) {
            if (!LoadROM(*j_os, &config.os, strprintf("%s.%s", json_path.c_str(), OS), msg)) {
                continue;
            }
        }

        if (!GetEnumValue(&config.type_id, j_config, TYPE)) {
            // Assume this is actually a valid config, just not supported by this version of b2. Note its JSON contents but do no more.
            config.SetJSONData(j_config);
        } else {
            std::string disc_interface_name;
            if (GetValue(&disc_interface_name, j_config, DISC_INTERFACE)) {
                config.disc_interface = FindDiscInterfaceByConfigName(disc_interface_name.c_str());
                if (!config.disc_interface) {
                    msg->w.f("unknown disc interface: %s\n", disc_interface_name.c_str());
                }
            }

            const nlohmann::json *j_roms = GetValue(j_config, ROMS);
            if (!j_roms || !j_roms->is_array() || j_roms->size() != 16) {
                msg->e.f("not an array with 16 entries: %s[%zu].%s\n", configs_path, config_idx, ROMS);
                continue;
            }

            for (size_t rom_idx = 0; rom_idx < 16; ++rom_idx) {
                if (!LoadROM((*j_roms)[rom_idx], &config.roms[rom_idx], strprintf("%s.%s[%zu]", json_path.c_str(), ROMS, rom_idx), msg)) {
                    continue;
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
                if (!LoadROM(*j_parasite_os, &parasite_os, strprintf("%s.%s", json_path.c_str(), PARASITE_OS), msg)) {
                    continue;
                }

                config.parasite_os_external_3MHz_65c02 = parasite_os;
                config.parasite_os_master_turbo = parasite_os;
            } else {
                if (const nlohmann::json *j_parasite_os_master_turbo = GetValue(j_config, PARASITE_OS_MASTER_TURBO)) {
                    if (!LoadROM(*j_parasite_os_master_turbo, &config.parasite_os_master_turbo, strprintf("%s.%s", json_path.c_str(), PARASITE_OS_MASTER_TURBO), msg)) {
                        continue;
                    }
                }

                if (const nlohmann::json *j_parasite_os_external_3MHz_65c02 = GetValue(j_config, PARASITE_OS_EXTERNAL_3MHZ_65C02)) {
                    if (!LoadROM(*j_parasite_os_external_3MHz_65c02, &config.parasite_os_external_3MHz_65c02, strprintf("%s.%s", json_path.c_str(), PARASITE_OS_EXTERNAL_3MHZ_65C02), msg)) {
                        continue;
                    }
                }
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

static bool LoadConfigs(rapidjson::Value *configs_json, const char *configs_path, Messages *msg) {
    for (rapidjson::SizeType config_idx = 0; config_idx < configs_json->Size(); ++config_idx) {
        rapidjson::Value *config_json = &(*configs_json)[config_idx];

        std::string json_path = strprintf("%s[%" PRIsizetype "]", configs_path, config_idx);

        if (!config_json->IsObject()) {
            msg->e.f("not an object: %s\n", json_path.c_str());
            continue;
        }

        BeebConfig config;

        nlohmann::json nlohmann_config_json = LoadNLohmannJSON(*config_json);

        if (!LoadConfigPartial(&config, nlohmann_config_json, msg)) {
            continue;
        }

        if (config.name.empty()) {
            continue;
        }

        rapidjson::Document::MemberIterator os_it = config_json->FindMember(OS);
        if (os_it != config_json->MemberEnd()) {
            if (!LoadROM(&os_it->value,
                         &config.os,
                         strprintf("%s.%s", json_path.c_str(), OS).c_str(),
                         msg)) {
                continue;
            }
        }

        if (!FindEnumMember(&config.type_id, config_json, TYPE, "BBC Micro type", &GetBBCMicroTypeIDEnumName, nullptr)) {
            // Assume this is actually a valid config, just not supported by this version of b2. Note its JSON contents but do no more.
            config.SetJSONData(std::move(nlohmann_config_json));
        } else {
            std::string disc_interface_name;
            if (FindStringMember(&disc_interface_name, config_json, DISC_INTERFACE, nullptr)) {
                config.disc_interface = FindDiscInterfaceByConfigName(disc_interface_name.c_str());
                if (!config.disc_interface) {
                    msg->w.f("unknown disc interface: %s\n", disc_interface_name.c_str());
                }
            }

            rapidjson::Value roms;
            if (!FindArrayMember(&roms, config_json, ROMS, msg)) {
                continue;
            }

            if (roms.Size() != 16) {
                msg->e.f("not an array with 16 entries: %s[%" PRIsizetype "].%s\n",
                         configs_path, config_idx, ROMS);
                continue;
            }

            for (rapidjson::SizeType rom_idx = 0; rom_idx < 16; ++rom_idx) {
                if (!LoadROM(&roms[rom_idx],
                             &config.roms[rom_idx],
                             strprintf("%s.%s[%" PRIsizetype "]", json_path.c_str(), ROMS, rom_idx),
                             msg)) {
                    continue;
                }
            }

            bool parasite;
            if (FindBoolMember(&parasite, config_json, PARASITE, msg)) {
                if (parasite) {
                    config.parasite_type = BBCMicroParasiteType_MasterTurbo;
                } else {
                    config.parasite_type = BBCMicroParasiteType_None;
                }
            }

            rapidjson::Document::MemberIterator parasite_os_it = config_json->FindMember(PARASITE_OS);
            if (parasite_os_it != config_json->MemberEnd()) {
                BeebConfig::ROM parasite_os;
                if (!LoadROM(&parasite_os_it->value,
                             &parasite_os,
                             strprintf("%s.%s", json_path.c_str(), PARASITE_OS).c_str(),
                             msg)) {
                    continue;
                }

                config.parasite_os_external_3MHz_65c02 = parasite_os;
                config.parasite_os_master_turbo = parasite_os;
            } else {
                parasite_os_it = config_json->FindMember(PARASITE_OS_MASTER_TURBO);
                if (parasite_os_it != config_json->MemberEnd()) {
                    if (!LoadROM(&parasite_os_it->value,
                                 &config.parasite_os_master_turbo,
                                 strprintf("%s.%s", json_path.c_str(), PARASITE_OS_MASTER_TURBO),
                                 msg)) {
                        continue;
                    }
                }

                parasite_os_it = config_json->FindMember(PARASITE_OS_EXTERNAL_3MHZ_65C02);
                if (parasite_os_it != config_json->MemberEnd()) {
                    if (!LoadROM(&parasite_os_it->value,
                                 &config.parasite_os_external_3MHz_65c02,
                                 strprintf("%s.%s", json_path.c_str(), PARASITE_OS_EXTERNAL_3MHZ_65C02),
                                 msg)) {
                        continue;
                    }
                }
            }

            std::string nvram_hex;
            if (FindStringMember(&nvram_hex, config_json, NVRAM, msg)) {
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

            j_config[OS] = SaveROM(config->os);
            j_config[TYPE] = SaveEnum(config->type_id);

            if (config->disc_interface) {
                j_config[DISC_INTERFACE] = config->disc_interface->config_name;
            } else {
                j_config[DISC_INTERFACE] = nullptr;
            }

            {
                nlohmann::json *j_roms = &(j_config[ROMS] = nlohmann::json::array());

                for (size_t rom_idx = 0; rom_idx < 16; ++rom_idx) {
                    j_roms->push_back(SaveROM(config->roms[rom_idx]));
                }
            }

            j_config[PARASITE_OS_MASTER_TURBO] = SaveROM(config->parasite_os_master_turbo);
            j_config[PARASITE_OS_EXTERNAL_3MHZ_65C02] = SaveROM(config->parasite_os_external_3MHz_65c02);

            if (!config->nvram.empty()) {
                j_config[NVRAM] = GetHexStringFromData(config->nvram);
            }

            j_configs.push_back(std::move(j_config));
        }
    }

    return j_configs;
}

static void SaveConfigs(JSONWriter<StringStream> *writer) {
    {
        auto configs_json = ArrayWriter(writer, NEW_CONFIGS);

        for (size_t config_idx = 0; config_idx < BeebWindows::GetNumConfigs(); ++config_idx) {
            const BeebConfig *config = BeebWindows::GetConfigByIndex(config_idx);

            auto config_json = ObjectWriter(writer);

            if (const nlohmann::json *json_data = config->GetJSONData()) {
                SaveNLohmannJSONObjectContents(writer, *json_data);
            } else {
                SaveNLohmannJSONObjectContents(writer, SaveConfigPartial(*config));

                writer->Key(OS);
                SaveROM(writer, config->os);

                writer->Key(TYPE);
                SaveEnum(writer, config->type_id);

                writer->Key(DISC_INTERFACE);
                if (!config->disc_interface) {
                    writer->Null();
                } else {
                    writer->String(config->disc_interface->config_name.c_str());
                }

                {
                    auto roms_json = ArrayWriter(writer, ROMS);

                    for (size_t j = 0; j < 16; ++j) {
                        SaveROM(writer, config->roms[j]);
                    }
                }

                writer->Key(PARASITE_OS_MASTER_TURBO);
                SaveROM(writer, config->parasite_os_master_turbo);

                writer->Key(PARASITE_OS_EXTERNAL_3MHZ_65C02);
                SaveROM(writer, config->parasite_os_external_3MHz_65c02);

                if (!config->nvram.empty()) {
                    writer->Key(NVRAM);
                    writer->String(GetHexStringFromData(config->nvram).c_str());
                }
            }
        }
    }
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

static void LoadNVRAM2(rapidjson::Value *nvram_json, std::vector<uint8_t> *nvram, Messages *msg, const char *key) {
    nvram->clear();

    std::string hex;
    if (FindStringMember(&hex, nvram_json, key, msg)) {
        if (!GetDataFromHexString(nvram, hex)) {
            nvram->clear();
        }
    }
}

static bool LoadNVRAM(const nlohmann::json &j_nvram, std::vector<uint8_t> *master_nvram, std::vector<uint8_t> *compact_nvram, Messages *msg) {
    LoadNVRAM2(j_nvram, master_nvram, msg, "Master");
    LoadNVRAM2(j_nvram, compact_nvram, msg, "MasterCompact");

    return true;
}

static bool LoadNVRAM(rapidjson::Value *nvram_json, std::vector<uint8_t> *master_nvram, std::vector<uint8_t> *compact_nvram, Messages *msg) {
    LoadNVRAM2(nvram_json, master_nvram, msg, "Master");
    LoadNVRAM2(nvram_json, compact_nvram, msg, "MasterCompact");

    return true;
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
        msg->e.f("%s: %s\n", exc_what.c_str(), JOYSTICKS);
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

static bool LoadJoysticks(rapidjson::Value *joysticks_json, Messages *msg) {
    JoysticksConfig config;

    rapidjson::Value device_names_json;
    if (FindArrayMember(&device_names_json, joysticks_json, DEVICE_NAMES, msg)) {

        for (uint8_t i = 0; i < device_names_json.Size() && i < NUM_BEEB_JOYSTICKS; ++i) {
            if (!device_names_json[i].IsString()) {
                msg->e.f("not a string: %s.%s[%u]\n", JOYSTICKS, DEVICE_NAMES, i);
                continue;
            }

            config.device_names[i] = device_names_json[i].GetString();
        }
    }

    FindBoolMember(&config.swap_joysticks_when_shared, joysticks_json, SWAP_JOYSTICKS_WHEN_SHARED, msg);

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

static void SaveJoysticks(JSONWriter<StringStream> *writer) {
    const JoysticksConfig config = GetJoysticksConfig();

    {
        auto joysticks_json = ObjectWriter(writer, JOYSTICKS);
        {
            auto device_names_json = ArrayWriter(writer, DEVICE_NAMES);

            for (uint8_t i = 0; i < NUM_BEEB_JOYSTICKS; ++i) {
                writer->String(config.device_names[i].c_str());
            }
        }

        writer->Key(SWAP_JOYSTICKS_WHEN_SHARED);
        writer->Bool(config.swap_joysticks_when_shared);
    }
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

static bool LoadWindows(rapidjson::Value *windows, Messages *msg) {
    nlohmann::json j = LoadNLohmannJSON(*windows);

    bool good = LoadWindows(j, msg);
    return good;
}

static void SaveWindows(JSONWriter<StringStream> *writer) {
    writer->Key(WINDOWS);
    SaveNLohmannJSON(writer, SaveWindows());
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

static bool LoadTrace(rapidjson::Value *trace_json, Messages *msg) {
    TraceUISettings settings;

    if (!LoadTrace(&settings, LoadNLohmannJSON(*trace_json), msg)) {
        return false;
    }

    SetDefaultTraceUISettings(settings);

    return true;
}

static void SaveTrace(JSONWriter<StringStream> *writer) {
    writer->Key(TRACE);
    SaveNLohmannJSON(writer, GetDefaultTraceUISettings());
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
        msg->e.f("%s: %s\n", exc_what.c_str(), BEEBLINK);
        return false;
    }

    BeebLinkHTTPHandler::SetServerURLs(beeblink.urls);
    return true;
}

static bool LoadBeebLink(rapidjson::Value *beeblink_json, Messages *msg) {
    std::vector<std::string> urls;

    rapidjson::Value urls_json;
    FindArrayMember(&urls_json, beeblink_json, URLS, msg);
    for (rapidjson::SizeType url_idx = 0; url_idx < urls_json.Size(); ++url_idx) {
        if (!urls_json[url_idx].IsString()) {
            msg->e.f("not a string: %s.%s[%u]\n", BEEBLINK, URLS, url_idx);
            continue;
        }

        urls.push_back(urls_json[url_idx].GetString());
    }

    BeebLinkHTTPHandler::SetServerURLs(urls);

    return true;
}

static nlohmann::json SaveBeebLink() {
    BeebLinkJSON beeblink;

    beeblink.urls = BeebLinkHTTPHandler::GetServerURLs();

    return beeblink;
}

static void SaveBeebLink(JSONWriter<StringStream> *writer) {
    std::vector<std::string> urls = BeebLinkHTTPHandler::GetServerURLs();

    {
        auto beeblink_json = ObjectWriter(writer, BEEBLINK);

        {
            auto urls_json = ArrayWriter(writer, URLS);

            for (const std::string &url : urls) {
                writer->String(url.c_str());
            }
        }
    }
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

bool LoadGlobalConfigRapidJSON(bool use_rapidjson, Messages *msg) {
    std::string fname = GetConfigFileName();
    if (fname.empty()) {
        msg->e.f("failed to load config file\n");
        msg->i.f("(couldn't get file name)\n");
        return false;
    }

    // Special-case handling to accommodate old-style config files.
    std::vector<uint8_t> master_nvram, compact_nvram;

    std::vector<char> data;
    if (LoadTextFile(&data, fname, msg, LoadFlag_MightNotExist)) {
        std::unique_ptr<rapidjson::Document> doc = LoadDocument(&data, msg);
        if (!doc) {
            return false;
        }

        nlohmann::json j_doc = LoadNLohmannJSON(*doc);

        if (use_rapidjson) {
            rapidjson::Value globals;
            if (FindObjectMember(&globals, doc.get(), GLOBALS, msg)) {
                LOGF(LOADSAVE, "Loading globals.\n");

                if (!LoadGlobals(&globals, msg)) {
                    return false;
                }
            }
        } else {
            if (const nlohmann::json *j_globals = GetValue(j_doc, GLOBALS)) {
                LOGF(LOADSAVE, "Loading globals.\n");

                if (!LoadGlobals(*j_globals, msg)) {
                    return false;
                }
            }
        }

        if (use_rapidjson) {
            rapidjson::Value recent_paths;
            if (FindObjectMember(&recent_paths, doc.get(), RECENT_PATHS, msg)) {
                LOGF(LOADSAVE, "Loading recent paths.\n");

                if (!LoadRecentPaths(&recent_paths, msg)) {
                    return false;
                }
            }
        } else {
            if (const nlohmann::json *j_recent_paths = GetValue(j_doc, RECENT_PATHS)) {
                LOGF(LOADSAVE, "Loading recent paths.\n");

                if (!LoadRecentPaths(*j_recent_paths, msg)) {
                    return false;
                }
            }
        }

        if (use_rapidjson) {
            rapidjson::Value selector_dialog_persistent_data;
            if (FindMember(&selector_dialog_persistent_data, doc.get(), SELECTOR_DIALOG_PERSISTENT_DATA, msg)) {
                LOGF(LOADSAVE, "Loading selector dialog persistent data.\n");

                if (!LoadSelectorDialogPersistentData(&selector_dialog_persistent_data, msg)) {
                    return false;
                }
            }
        } else {
            if (const nlohmann::json *j_selector_dialog_persistent_data = GetValue(j_doc, SELECTOR_DIALOG_PERSISTENT_DATA)) {
                LOGF(LOADSAVE, "Loading selector dialog persistent data.\n");

                // Currently, don't fail. It's not important enough.
                LoadSelectorDialogPersistentData(*j_selector_dialog_persistent_data, nullptr);
            }
        }

        if (use_rapidjson) {
            rapidjson::Value keymaps;
            if (FindArrayMember(&keymaps, doc.get(), OLD_KEYMAPS, msg)) {
                LOGF(LOADSAVE, "Loading keymaps.\n");

                AddDefaultBeebKeymaps();

                if (!LoadKeymaps(&keymaps, OLD_KEYMAPS, msg)) {
                    return false;
                }
            } else if (FindArrayMember(&keymaps, doc.get(), NEW_KEYMAPS, msg)) {
                LOGF(LOADSAVE, "Loading keymaps.\n");

                // custom keymaps
                if (!LoadKeymaps(&keymaps, NEW_KEYMAPS, msg)) {
                    return false;
                }
            }
        } else {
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
        }

        // need at least 1 keymap for loading the default keymap.
        EnsureDefaultBeebKeymapsAvailable();

        if (use_rapidjson) {
            rapidjson::Value shortcuts;
            if (FindObjectMember(&shortcuts, doc.get(), SHORTCUTS, msg)) {
                LOGF(LOADSAVE, "Loading keyboard shortcuts.\n");

                if (!LoadShortcuts(&shortcuts, msg)) {
                    return false;
                }
            }
        } else {
            if (const nlohmann::json *j_shortcuts = GetValue(j_doc, SHORTCUTS)) {
                LOGF(LOADSAVE, "Loading keyboard shortcuts.\n");

                if (!LoadShortcuts(*j_shortcuts, msg)) {
                    return false;
                }
            }
        }

        if (use_rapidjson) {
            rapidjson::Value windows;
            if (FindObjectMember(&windows, doc.get(), WINDOWS, msg)) {
                if (!LoadWindows(&windows, msg)) {
                    return false;
                }
            }
        } else {
            if (const nlohmann::json *j_windows = GetValue(j_doc, WINDOWS)) {
                if (!LoadWindows(*j_windows, msg)) {
                    return false;
                }
            }
        }

        if (use_rapidjson) {
            rapidjson::Value configs;
            if (FindArrayMember(&configs, doc.get(), OLD_CONFIGS, msg)) {
                LOGF(LOADSAVE, "Loading configs.\n");

                AddDefaultBeebConfigs(true);

                if (!LoadConfigs(&configs, OLD_CONFIGS, msg)) {
                    return false;
                }
            } else if (FindArrayMember(&configs, doc.get(), NEW_CONFIGS, msg)) {
                LOGF(LOADSAVE, "Loading configs.\n");

                if (!LoadConfigs(&configs, NEW_CONFIGS, msg)) {
                    return false;
                }

                AddDefaultBeebConfigs(false);
            }
        } else {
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
        }

        if (use_rapidjson) {
            rapidjson::Value trace;
            if (FindObjectMember(&trace, doc.get(), TRACE, msg)) {
                LOGF(LOADSAVE, "Loading trace.\n");

                if (!LoadTrace(&trace, msg)) {
                    return false;
                }
            }
        } else {
            if (const nlohmann::json *j_trace = GetValue(j_doc, TRACE)) {
                LOGF(LOADSAVE, "Loading trace.\n");

                if (!LoadTrace(*j_trace, msg)) {
                    return false;
                }
            }
        }

        if (use_rapidjson) {
            rapidjson::Value beeblink;
            if (FindObjectMember(&beeblink, doc.get(), BEEBLINK, msg)) {
                LOGF(LOADSAVE, "Loading BeebLink.\n");

                if (!LoadBeebLink(&beeblink, msg)) {
                    return false;
                }
            }
        } else {
            if (const nlohmann::json *j_beeblink = GetValue(j_doc, BEEBLINK)) {
                LOGF(LOADSAVE, "Loading BeebLink.\n");

                if (!LoadBeebLink(*j_beeblink, msg)) {
                    return false;
                }
            }
        }

        if (use_rapidjson) {
            // Only 2 types of NVRAM were ever supported by the old-style NVRAM
            // setup.
            rapidjson::Value nvram;
            if (FindObjectMember(&nvram, doc.get(), NVRAM, msg)) {
                LOGF(LOADSAVE, "Loading old NVRAM.\n");

                if (!LoadNVRAM(&nvram, &master_nvram, &compact_nvram, msg)) {
                    return false;
                }
            }
        } else {
            if (const nlohmann::json *j_nvram = GetValue(j_doc, NVRAM)) {
                LOGF(LOADSAVE, "Loading old NVRAM.\n");

                if (!LoadNVRAM(*j_nvram, &master_nvram, &compact_nvram, msg)) {
                    return false;
                }
            }
        }

        if (use_rapidjson) {
            rapidjson::Value joysticks;
            if (FindObjectMember(&joysticks, doc.get(), JOYSTICKS, msg)) {
                LOGF(LOADSAVE, "Loading joysticks.\n");

                if (!LoadJoysticks(&joysticks, msg)) {
                    return false;
                }
            }
        } else {
            if (const nlohmann::json *j_joysticks = GetValue(j_doc, JOYSTICKS)) {
                LOGF(LOADSAVE, "Loading joysticks.\n");

                if (!LoadJoysticks(*j_joysticks, msg)) {
                    return false;
                }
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

bool SaveGlobalConfigRapidJSON(bool use_rapidjson, Messages *messages) {
    std::string fname = GetConfigFileName();
    if (fname.empty()) {
        messages->e.f("failed to save config file: %s\n", fname.c_str());
        messages->i.f("(couldn't get file name)\n");
        return false;
    }

    if (!PathCreateFolder(PathGetFolder(fname))) {
        int e = errno;

        messages->e.f("failed to save config file: %s\n", fname.c_str());
        messages->i.f("(failed to create folder: %s)\n", strerror(e));
        return false;
    }

    if (use_rapidjson) {
        std::string json;
        {
            StringStream stream(&json);
            JSONWriter<StringStream> writer(stream);

            auto root = ObjectWriter(&writer);

            SaveGlobals(&writer);

            SaveRecentPaths(&writer);

            SaveSelectorDialogPersistentData(&writer);

            SaveKeymaps(&writer);

            SaveShortcuts(&writer);

            SaveWindows(&writer);

            SaveTrace(&writer);

            SaveBeebLink(&writer);

            SaveConfigs(&writer);

            SaveJoysticks(&writer);
        }

        if (!SaveTextFile(json, fname, messages)) {
            return false;
        }
    } else {
        nlohmann::json j;

        j[GLOBALS] = SaveGlobals();
        j[RECENT_PATHS] = SaveRecentPaths();
        j[SELECTOR_DIALOG_PERSISTENT_DATA] = SaveSelectorDialogPersistentData();
        j[NEW_KEYMAPS] = SaveKeymaps();
        j[SHORTCUTS] = SaveShortcuts();
        j[WINDOWS] = SaveWindows();
        j[TRACE] = SaveTrace();
        j[BEEBLINK] = SaveBeebLink();
        j[NEW_CONFIGS] = SaveConfigs();
        j[JOYSTICKS] = SaveJoysticks();

        if (!SaveJSONFile(j, fname, messages)) {
            return false;
        }
    }

    return true;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////
