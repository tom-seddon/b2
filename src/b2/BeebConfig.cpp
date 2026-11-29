#include <shared/system.h>
#include "BeebConfig.h"
#include <beeb/BBCMicro.h>
#include "load_save.h"
#include <shared/log.h>
#include <shared/debug.h>
#include "Messages.h"
#include <beeb/DiscInterface.h>
#include <stdlib.h>
#include "conf.h"
#include "load_save.h"
#include <beeb/DiscImage.h>
#include "misc.h"
#include <shared/file_io.h>
#include <beeb/HardDiskImage.h>
#include "roms.h"
#include <shared/enums.h>

#include <shared/enum_def.h>
#include "BeebConfig.inl"
#include <shared/enum_end.h>

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

void SetROMDefaults(bool *writeable, ROMType *type) {
    if (writeable) {
        *writeable = false;
    }

    if (type) {
        *type = ROMType_16KB;
    }
}

struct ROMJSON {
    std::optional<Enum<StandardROM>> standard_rom;
    std::optional<std::string> file_name;
    std::optional<bool> writeable = false;
    std::optional<Enum<ROMType>> type;
};
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(ROMJSON, standard_rom, file_name, writeable, type);

static void to_json_rom(nlohmann::json &j, const BeebConfig::ROM &rom, const bool *writeable_, const ROMType *type) {
    bool writeable = writeable_ && *writeable_;

    if (!writeable && !rom.standard_rom && rom.file_name.empty()) {
        j = nullptr;
        return;
    }

    // Annoyingly, this is no good, at least not while there's a test comparing
    // it to the original rapidjson output. std::optional values without a value
    // are serialized as nullptr.

    //ROMJSON rom_json;

    //if (writeable) {
    //    rom_json.writeable = true;
    //}

    //if (rom.standard_rom) {
    //    rom_json.standard_rom = rom.standard_rom->rom;
    //} else {
    //    if (!rom.file_name.empty()) {
    //        rom_json.file_name = rom.file_name;
    //        rom_json.type = type ? *type : ROMType_16KB;
    //    }
    //}

    //j = rom_json;

    if (writeable) {
        j["writeable"] = true;
    }

    if (rom.standard_rom) {
        j["standard_rom"] = Enum<StandardROM>(rom.standard_rom->rom);
    } else {
        if (!rom.file_name.empty()) {
            j["file_name"] = rom.file_name;
            j["type"] = Enum<ROMType>(type ? *type : ROMType_16KB);
        }
    }
}

void to_json(nlohmann::json &j, const BeebConfig::SidewaysROM &rom) {
    to_json_rom(j, rom, &rom.writeable, &rom.type);
}

void to_json(nlohmann::json &j, const BeebConfig::ROM &rom) {
    to_json_rom(j, rom, nullptr, nullptr);
}

static void from_json_rom(const nlohmann::json &j, BeebConfig::ROM &rom, bool *writeable, ROMType *type) {
    if (j.is_null()) {
        rom.file_name.clear();
        rom.standard_rom = nullptr;
        SetROMDefaults(writeable, type);
    } else if (j.is_string()) {
        // legacy format - as previously used for OS.
        rom.file_name = j.get<std::string>();

        // it might actually be a standard ROM, but...
        rom.standard_rom = nullptr;

        SetROMDefaults(writeable, type);
    } else if (j.is_object()) {
        rom.standard_rom = nullptr;
        rom.file_name.clear();

        ROMJSON rom_json = j.get<ROMJSON>();

        if (rom_json.standard_rom.has_value()) {
            rom.standard_rom = FindBeebROM(*rom_json.standard_rom);
        } else if (rom_json.file_name.has_value()) {
            rom.file_name = *rom_json.file_name;
        }

        SetROMDefaults(writeable, type);

        if (writeable) {
            if (rom_json.writeable.has_value()) {
                *writeable = *rom_json.writeable;
            }
        }

        if (type) {
            if (rom_json.type.has_value()) {
                *type = *rom_json.type;
            }
        }
    } else {
        throw nlohmann::json::type_error::create(302, "not object/string/null", nullptr);
    }
}

void from_json(const nlohmann::json &j, BeebConfig::SidewaysROM &rom) {
    from_json_rom(j, rom, &rom.writeable, &rom.type);
}

void from_json(const nlohmann::json &j, BeebConfig::ROM &rom) {
    from_json_rom(j, rom, nullptr, nullptr);
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

ROMType BeebConfig::SidewaysROM::GetROMType() const {
    if (this->standard_rom) {
        return this->standard_rom->type;
    } else {
        return this->type;
    }
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

static bool LoadROM2(std::vector<uint8_t> *data, const BeebConfig::ROM &rom, size_t size, const LogSet &logs) {
    std::string path;
    if (rom.standard_rom) {
        path = rom.standard_rom->GetAssetPath();
    } else {
        path = rom.file_name;
    }

    if (!LoadFile(data, path, &logs)) {
        return false;
    }

    if (data->size() > size) {
        logs.e.f(
            "ROM too large (%zu bytes; max: %zu bytes): %s\n",
            data->size(),
            size,
            path.c_str());
        return false;
    }

    return true;
}

template <size_t SIZE>
static std::shared_ptr<std::array<uint8_t, SIZE>> LoadOSROM(const BeebConfig::ROM &rom, const LogSet &logs) {
    std::vector<uint8_t> data;
    if (!LoadROM2(&data, rom, SIZE, logs)) {
        return nullptr;
    }

    auto result = std::make_shared<std::array<uint8_t, SIZE>>();
    for (size_t i = 0; i < SIZE; ++i) {
        (*result)[i] = 0;
    }

    // fill the OS ROM backwards. The vectors are at the end.
    for (size_t i = 0; i < data.size(); ++i) {
        (*result)[result->size() - data.size() + i] = data[i];
    }

    return result;
}

static std::shared_ptr<std::vector<uint8_t>> LoadSidewaysROM(const BeebConfig::SidewaysROM &rom,
                                                             const LogSet &logs) {
    const ROMTypeMetadata *metadata = GetROMTypeMetadata(rom.GetROMType());

    if (metadata->num_bytes == 0) {
        logs.e.f("ROM type not loadable from file: %s\n", metadata->description);
        return nullptr;
    }

    std::vector<uint8_t> data;
    if (!LoadROM2(&data, rom, metadata->num_bytes, logs)) {
        return nullptr;
    }

    // Ensure the ROM data is the right size.
    data.resize(metadata->num_bytes);

    auto result = std::make_shared<std::vector<uint8_t>>(std::move(data));
    return result;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

void BeebConfig::ResetNVRAM() {
    switch (this->nvram_type) {
    default:
        ASSERT(false);
        [[fallthrough]];
    case BeebConfigNVRAMType_None:
    BeebConfigNVRAMType_None:
        this->nvram.clear();
        break;

    case BeebConfigNVRAMType_Unknown:
        // Handle the case where the BeebConfig was set up before the nvram_type
        // field was added. (This only really causes a problem in the Master
        // Compact case, as the NVRAM contents aren't always cross-variant
        // compatible. None of the GitHub releases are affected.)
        switch (this->type_id) {
        default:
            ASSERT(false);
            [[fallthrough]];
        case BBCMicroTypeID_B:
        case BBCMicroTypeID_BPlus:
        case BBCMicroTypeID_Electron:
            goto BeebConfigNVRAMType_None;

        case BBCMicroTypeID_Master:
            goto BeebConfigNVRAMType_Master128;

        case BBCMicroTypeID_MasterCompact:
            goto BeebConfigNVRAMType_MasterCompact;
        }
        break;

    case BeebConfigNVRAMType_Master128:
    BeebConfigNVRAMType_Master128:
        this->nvram = GetDefaultMaster128NVRAM();
        break;

    case BeebConfigNVRAMType_MasterCompact:
    BeebConfigNVRAMType_MasterCompact:
        this->nvram = GetDefaultMasterCompactNVRAM();
        break;

    case BeebConfigNVRAMType_MasterCompactInternational:
        this->nvram = GetDefaultMasterCompactNVRAM();

        this->nvram[10] = 0xf9;
        this->nvram[11] = 0xe3;
        this->nvram[12] = 32;
        this->nvram[13] = 8;
        this->nvram[14] = 10;
        this->nvram[15] = 44;
        this->nvram[16] = 128;
        this->nvram[18] = 3;
        this->nvram[19] = 4;
        this->nvram[127] = 0xb2;

        break;
    }
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

bool BeebConfig::IsUsable() const {
    if (this->GetJSONData()) {
        return false;
    } else {
        return true;
    }
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

const nlohmann::json *BeebConfig::GetJSONData() const {
    if (m_json_data.is_null()) {
        return nullptr;
    } else {
        return &m_json_data;
    }
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

void BeebConfig::SetJSONData(nlohmann::json json_data) {
    m_json_data = std::move(json_data);
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

static std::vector<BeebConfig> g_default_configs;

std::vector<uint8_t> GetDefaultMaster128NVRAM() {
    std::vector<uint8_t> nvram(50);

    nvram[5] = 0xC9;  // 5 - LANG 12; FS 9
    nvram[6] = 0xFF;  // 6 - INSERT 0 ... INSERT 7
    nvram[7] = 0xFF;  // 7 - INSERT 8 ... INSERT 15
    nvram[8] = 0x00;  // 8
    nvram[9] = 0x00;  // 9
    nvram[10] = 0x17; //10 - MODE 7; SHADOW 0; TV 0 1
    nvram[11] = 0x80; //11 - FLOPPY
    nvram[12] = 55;   //12 - DELAY 55
    nvram[13] = 0x03; //13 - REPEAT 3
    nvram[14] = 0x00; //14
    nvram[15] = 0x01; //15 - TUBE
    nvram[16] = 0x02; //16 - LOUD; INTUBE

    return nvram;
}

std::vector<uint8_t> GetDefaultMasterCompactNVRAM() {
    std::vector<uint8_t> nvram(128);

    nvram[5] = 0xED;  // 5 - LANG 14; FS 13
    nvram[6] = 0xFF;  // 6 - INSERT 0 ... INSERT 7
    nvram[7] = 0xFF;  // 7 - INSERT 8 ... INSERT 15
    nvram[8] = 0x00;  // 8
    nvram[9] = 0x00;  // 9
    nvram[10] = 0x17; //10 - MODE 7; SHADOW 0; TV 0 1
    nvram[11] = 0xC0; //11 - FLOPPY; NODIR
    nvram[12] = 55;   //12 - DELAY 55
    nvram[13] = 0x03; //13 - REPEAT 3
    nvram[14] = 0x00; //14
    nvram[15] = 0x01; //15 - TUBE
    nvram[16] = 0x02; //16 - LOUD
    nvram[17] = 0x00; //17 - unused?
    nvram[18] = 0x00; //18 - joystick settings
    nvram[19] = 0x00; //19 - country code

    // Additional flag to indicate contents are valid.
    //
    // Values for this are $b0 for MOS 5.00/MOS 5.10 or $b2 for MOS I5.10C/MOS
    // 5.11.
    nvram[127] = 0xb0;

    return nvram;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

static BeebConfig GetBConfig(const DiscInterface *di) {
    BeebConfig config;

    config.name = std::string("B/") + di->display_name;

    config.type_id = BBCMicroTypeID_B;
    config.disc_interface = di;

    config.os.standard_rom = &BEEB_ROM_OS12;
    config.roms[15].standard_rom = &BEEB_ROM_BASIC2;
    config.roms[14].standard_rom = FindBeebROM(config.disc_interface->fs_rom);
    config.roms[13].writeable = true;

    return config;
}

void InitDefaultBeebConfigs() {
    ASSERT(g_default_configs.empty());

    for (size_t i = 0; MODEL_B_DISC_INTERFACES[i]; ++i) {
        g_default_configs.push_back(GetBConfig(MODEL_B_DISC_INTERFACES[i]));
    }

    // B+/B+128
    {
        BeebConfig config;

        config.name = "B+";
        config.disc_interface = &DISC_INTERFACE_ACORN_1770;

        config.type_id = BBCMicroTypeID_BPlus;
        config.os.standard_rom = &BEEB_ROM_BPLUS_MOS;
        config.roms[15].standard_rom = &BEEB_ROM_BASIC2;
        config.roms[14].standard_rom = FindBeebROM(config.disc_interface->fs_rom);

        g_default_configs.push_back(config);

        config.name = "B+128";

        config.roms[0].writeable = true;
        config.roms[1].writeable = true;
        config.roms[12].writeable = true;
        config.roms[13].writeable = true;

        g_default_configs.push_back(config);
    }

    // Master 128 MOS 3.20
    {
        BeebConfig config;

        config.name = "Master 128 (MOS 3.20)";
        config.disc_interface = &DISC_INTERFACE_MASTER128;
        config.type_id = BBCMicroTypeID_Master;
        config.os.standard_rom = FindBeebROM(StandardROM_MOS320_MOS);
        config.roms[15].standard_rom = FindBeebROM(StandardROM_MOS320_TERMINAL);
        config.roms[14].standard_rom = FindBeebROM(StandardROM_MOS320_VIEW);
        config.roms[13].standard_rom = FindBeebROM(StandardROM_MOS320_ADFS);
        config.roms[12].standard_rom = FindBeebROM(StandardROM_MOS320_BASIC4);
        config.roms[11].standard_rom = FindBeebROM(StandardROM_MOS320_EDIT);
        config.roms[10].standard_rom = FindBeebROM(StandardROM_MOS320_VIEWSHEET);
        config.roms[9].standard_rom = FindBeebROM(StandardROM_MOS320_DFS);
        config.roms[7].writeable = true;
        config.roms[6].writeable = true;
        config.roms[5].writeable = true;
        config.roms[4].writeable = true;
        config.nvram_type = BeebConfigNVRAMType_Master128;

        g_default_configs.push_back(config);
    }

    // Master 128 MOS 3.50
    {
        BeebConfig config;

        config.name = "Master 128 (MOS 3.50)";
        config.disc_interface = &DISC_INTERFACE_MASTER128;
        config.type_id = BBCMicroTypeID_Master;
        config.os.standard_rom = FindBeebROM(StandardROM_MOS350_MOS);
        config.roms[15].standard_rom = FindBeebROM(StandardROM_MOS350_TERMINAL);
        config.roms[14].standard_rom = FindBeebROM(StandardROM_MOS350_VIEW);
        config.roms[13].standard_rom = FindBeebROM(StandardROM_MOS350_ADFS);
        config.roms[12].standard_rom = FindBeebROM(StandardROM_MOS350_BASIC4);
        config.roms[11].standard_rom = FindBeebROM(StandardROM_MOS350_EDIT);
        config.roms[10].standard_rom = FindBeebROM(StandardROM_MOS350_VIEWSHEET);
        config.roms[9].standard_rom = FindBeebROM(StandardROM_MOS350_DFS);
        config.roms[7].writeable = true;
        config.roms[6].writeable = true;
        config.roms[5].writeable = true;
        config.roms[4].writeable = true;
        config.nvram_type = BeebConfigNVRAMType_Master128;

        g_default_configs.push_back(config);
    }

    // Master Turbo MOS 3.20
    {
        BeebConfig config;

        config.name = "Master Turbo (MOS 3.20)";
        config.disc_interface = &DISC_INTERFACE_MASTER128;
        config.type_id = BBCMicroTypeID_Master;
        config.os.standard_rom = FindBeebROM(StandardROM_MOS320_MOS);
        config.roms[15].standard_rom = FindBeebROM(StandardROM_MOS320_TERMINAL);
        config.roms[14].standard_rom = FindBeebROM(StandardROM_MOS320_VIEW);
        config.roms[13].standard_rom = FindBeebROM(StandardROM_MOS320_ADFS);
        config.roms[12].standard_rom = FindBeebROM(StandardROM_MOS320_BASIC4);
        config.roms[11].standard_rom = FindBeebROM(StandardROM_MOS320_EDIT);
        config.roms[10].standard_rom = FindBeebROM(StandardROM_MOS320_VIEWSHEET);
        config.roms[9].standard_rom = FindBeebROM(StandardROM_MOS320_DFS);
        config.roms[7].writeable = true;
        config.roms[6].writeable = true;
        config.roms[5].writeable = true;
        config.roms[4].writeable = true;
        config.parasite_type = BBCMicroParasiteType_MasterTurbo;
        config.feature_flags = BeebConfigFeatureFlag_MasterTurbo;
        config.nvram_type = BeebConfigNVRAMType_Master128;

        g_default_configs.push_back(config);
    }

    // Master Turbo MOS 3.50
    {
        BeebConfig config;

        config.name = "Master Turbo (MOS 3.50)";
        config.disc_interface = &DISC_INTERFACE_MASTER128;
        config.type_id = BBCMicroTypeID_Master;
        config.os.standard_rom = FindBeebROM(StandardROM_MOS350_MOS);
        config.roms[15].standard_rom = FindBeebROM(StandardROM_MOS350_TERMINAL);
        config.roms[14].standard_rom = FindBeebROM(StandardROM_MOS350_VIEW);
        config.roms[13].standard_rom = FindBeebROM(StandardROM_MOS350_ADFS);
        config.roms[12].standard_rom = FindBeebROM(StandardROM_MOS350_BASIC4);
        config.roms[11].standard_rom = FindBeebROM(StandardROM_MOS350_EDIT);
        config.roms[10].standard_rom = FindBeebROM(StandardROM_MOS350_VIEWSHEET);
        config.roms[9].standard_rom = FindBeebROM(StandardROM_MOS350_DFS);
        config.roms[7].writeable = true;
        config.roms[6].writeable = true;
        config.roms[5].writeable = true;
        config.roms[4].writeable = true;
        config.parasite_type = BBCMicroParasiteType_MasterTurbo;
        config.feature_flags = BeebConfigFeatureFlag_MasterTurbo;
        config.nvram_type = BeebConfigNVRAMType_Master128;

        g_default_configs.push_back(config);
    }

    // BBC B with 6502 second processor
    {
        BeebConfig config = GetBConfig(&DISC_INTERFACE_ACORN_1770);

        config.name += " + 6502 second processor";
        config.parasite_type = BBCMicroParasiteType_External3MHz6502;
        config.feature_flags = BeebConfigFeatureFlag_6502SecondProcessor;

        g_default_configs.push_back(config);
    }

    // Master Compact MOS 5.00
    {
        BeebConfig config;

        config.name = "Master Compact (MOS 5.00)";
        config.disc_interface = &DISC_INTERFACE_MASTER128;
        config.type_id = BBCMicroTypeID_MasterCompact;
        config.os.standard_rom = &BEEB_ROM_MOS500_MOS_ROM;
        config.roms[15].standard_rom = &BEEB_ROM_MOS500_SIDEWAYS_ROM_F;
        config.roms[14].standard_rom = &BEEB_ROM_MOS500_SIDEWAYS_ROM_E;
        config.roms[13].standard_rom = &BEEB_ROM_MOS500_SIDEWAYS_ROM_D;
        config.roms[7].writeable = true;
        config.roms[6].writeable = true;
        config.roms[5].writeable = true;
        config.roms[4].writeable = true;
        config.feature_flags = BeebConfigFeatureFlag_MasterCompact;
        config.nvram_type = BeebConfigNVRAMType_MasterCompact;

        g_default_configs.push_back(config);
    }

    // Master Compact MOS 5.10
    {
        BeebConfig config;

        config.name = "Master Compact (MOS 5.10)";
        config.disc_interface = &DISC_INTERFACE_MASTER128;
        config.type_id = BBCMicroTypeID_MasterCompact;
        config.os.standard_rom = &BEEB_ROM_MOS510_MOS_ROM;
        config.roms[15].standard_rom = &BEEB_ROM_MOS510_SIDEWAYS_ROM_F;
        config.roms[14].standard_rom = &BEEB_ROM_MOS510_SIDEWAYS_ROM_E;
        config.roms[13].standard_rom = &BEEB_ROM_MOS510_SIDEWAYS_ROM_D;
        config.roms[7].writeable = true;
        config.roms[6].writeable = true;
        config.roms[5].writeable = true;
        config.roms[4].writeable = true;
        config.feature_flags = BeebConfigFeatureFlag_MasterCompact;
        config.nvram_type = BeebConfigNVRAMType_MasterCompact;

        g_default_configs.push_back(config);
    }

    // Master Compact MOS 5.11i
    {
        BeebConfig config;

        config.name = "Master Compact (MOS 5.11i+Arabic)";
        config.disc_interface = &DISC_INTERFACE_MASTER128;
        config.type_id = BBCMicroTypeID_MasterCompact;
        config.os.standard_rom = &BEEB_ROM_MOS511i_MOS_ROM;
        config.roms[15].standard_rom = &BEEB_ROM_MOS511i_SIDEWAYS_ROM_F;
        config.roms[14].standard_rom = &BEEB_ROM_MOS511i_SIDEWAYS_ROM_E;
        config.roms[13].standard_rom = &BEEB_ROM_MOS511i_SIDEWAYS_ROM_D;
        config.roms[8].standard_rom = &BEEB_ROM_MOS511i_ARABIC;
        config.roms[7].writeable = true;
        config.roms[6].writeable = true;
        config.roms[5].writeable = true;
        config.roms[4].writeable = true;
        config.roms[2].standard_rom = &BEEB_ROM_MOS511i_INTERNATIONAL;
        config.feature_flags = BeebConfigFeatureFlag_MasterCompactArabic;
        config.nvram_type = BeebConfigNVRAMType_MasterCompactInternational;

        g_default_configs.push_back(config);
    }

    // Olivetti PC 128S
    {
        BeebConfig config;

        config.name = "Olivetti PC 128 S";
        config.disc_interface = &DISC_INTERFACE_MASTER128;
        config.type_id = BBCMicroTypeID_MasterCompact;
        config.os.standard_rom = &BEEB_ROM_MOSI510C_MOS_ROM;
        config.roms[15].standard_rom = &BEEB_ROM_MOSI510C_SIDEWAYS_ROM_F;
        config.roms[14].standard_rom = &BEEB_ROM_MOSI510C_SIDEWAYS_ROM_E;
        config.roms[13].standard_rom = &BEEB_ROM_MOSI510C_SIDEWAYS_ROM_D;
        config.roms[7].writeable = true;
        config.roms[6].writeable = true;
        config.roms[5].writeable = true;
        config.roms[4].writeable = true;
        config.feature_flags = BeebConfigFeatureFlag_OlivettiPC128S;
        config.nvram_type = BeebConfigNVRAMType_MasterCompactInternational;

        g_default_configs.push_back(config);
    }

    {
        BeebConfig config;

        config.name = "Electron/Plus 1";
        config.disc_interface = nullptr;
        config.type_id = BBCMicroTypeID_Electron;
        config.os.standard_rom = &BEEB_ROM_ELECTRON_MOS;
        config.roms[12].standard_rom = &BEEB_ROM_AP6;
        config.roms[11].standard_rom = &BEEB_ROM_BASIC2;
        config.feature_flags = BeebConfigFeatureFlag_Electron;

        g_default_configs.push_back(config);
    }

    {
        BeebConfig config;

        config.name = "Electron/Plus 1/Plus 3";
        config.disc_interface = &DISC_INTERFACE_PLUS_3;
        config.type_id = BBCMicroTypeID_Electron;
        config.os.standard_rom = &BEEB_ROM_ELECTRON_MOS;
        config.roms[13].standard_rom = &BEEB_ROM_PLUS_3_ADFS;
        config.roms[12].standard_rom = &BEEB_ROM_AP6;
        config.roms[11].standard_rom = &BEEB_ROM_BASIC2;
        config.feature_flags = BeebConfigFeatureFlag_Electron;

        g_default_configs.push_back(config);
    }

    for (BeebConfig &config : g_default_configs) {
        config.ResetNVRAM();

        config.base_default_config_name = config.name;
        config.parasite_os_external_3MHz_65c02.standard_rom = FindBeebROM(StandardROM_TUBE110);
        config.parasite_os_master_turbo.standard_rom = FindBeebROM(StandardROM_MasterTurboParasite);
    }
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

size_t GetNumDefaultBeebConfigs() {
    return g_default_configs.size();
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

const BeebConfig *GetDefaultBeebConfigByIndex(size_t index) {
    ASSERT(index < g_default_configs.size());

    return &g_default_configs[index];
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

bool BeebLoadedConfig::Load(
    BeebLoadedConfig *dest,
    const BeebConfig &src,
    const BeebConfigArguments &arguments,
    const LogSet &logs) {
    if (!src.IsUsable()) {
        logs.e.f("Config is not compatible with this version of b2: %s\n", src.name.c_str());
        return false;
    }

    dest->config = src;
    dest->arguments = arguments;

    size_t sideways_roms_end;
    if (dest->config.os.standard_rom || dest->config.os_rom_type == OSROMType_16KB) {
        dest->os = LoadOSROM<16384>(dest->config.os, logs);
        if (!dest->os) {
            return false;
        }

        sideways_roms_end = 16;
    } else {
        // Adjust the arguments so they can be used to recreate the actual config.
        if (dest->config.os_rom_type >= OSROMType_MultiOSBank0 && dest->config.os_rom_type <= OSROMType_MultiOSBank3) {
            if (dest->arguments.multi_os_bank >= 0 && dest->arguments.multi_os_bank <= 3) {
                dest->config.os_rom_type = (OSROMType)(OSROMType_MultiOSBank0 + dest->arguments.multi_os_bank);
            } else {
                dest->arguments.multi_os_bank = dest->config.os_rom_type - OSROMType_MultiOSBank0;
            }
        } else {
            dest->arguments.multi_os_bank = -1;
        }

        const OSROMTypeMetadata *metadata = GetOSROMTypeMetadata(dest->config.os_rom_type);
        ASSERT(metadata);

        std::vector<uint8_t> data;
        if (!LoadFile(&data, dest->config.os.file_name, &logs)) {
            return false;
        }

        if (data.size() != metadata->file_size_bytes) {
            logs.e.f("%s ROM is %zu bytes, not %zu bytes as expected: %s\n", metadata->description, data.size(), data.size(), dest->config.os.file_name.c_str());
            return false;
        }

        sideways_roms_end = 16 - GetNumNonOSSidewaysROMs(dest->config.os_rom_type);

        size_t offset = metadata->rom_offset;

        auto os = std::make_shared<std::array<uint8_t, 16384>>();
        for (size_t i = 0; i < 16384; ++i) {
            (*os)[i] = data[offset + i];
        }
        offset += 16384;

        dest->os = os;

        for (size_t i = sideways_roms_end; i < 16; ++i) {
            // the values involved will not be large enough to cause
            // problems if casted to ptrdiff_t.
            dest->roms[i] = std::make_shared<std::vector<uint8_t>>(data.begin() + (ptrdiff_t)offset, data.begin() + (ptrdiff_t)offset + 16384);
            offset += 16384;
        }
        ASSERT((size_t)(offset - metadata->rom_offset) == metadata->rom_size_bytes);
    }

    for (size_t i = 0; i < sideways_roms_end; ++i) {
        BeebConfig::SidewaysROM *rom = &dest->config.roms[i];

        if (rom->standard_rom || !rom->file_name.empty()) {
            dest->roms[i] = LoadSidewaysROM(*rom, logs);

            // Allow a sideways ROM load failure. The message will get printed
            // out.
        }
    }

    if (IsExternalParasite(dest->config.type_id, dest->config.parasite_type)) {
        if (!dest->arguments.external_parasite_enabled.has_value()) {
            dest->arguments.external_parasite_enabled = true;
        }
    } else {
        dest->arguments.external_parasite_enabled.reset();
    }

    const BeebConfig::ROM *parasite_os;
    switch (dest->config.parasite_type) {
    default:
        ASSERT(false);
        [[fallthrough]];
    case BBCMicroParasiteType_None:
        parasite_os = nullptr;
        break;

    case BBCMicroParasiteType_MasterTurbo:
        parasite_os = &dest->config.parasite_os_master_turbo;
        break;

    case BBCMicroParasiteType_External3MHz6502:
        parasite_os = &dest->config.parasite_os_external_3MHz_65c02;
        break;
    }

    if (parasite_os) {
        if (parasite_os->standard_rom || !parasite_os->file_name.empty()) {
            dest->parasite_os = LoadOSROM<4096>(*parasite_os, logs);
            if (!dest->parasite_os) {
                return false;
            }
        }
    }

    bool any_hard_disk_failures = false;
    for (size_t i = 0; i < NUM_HARD_DISKS; ++i) {
        if (!src.hard_disk_dat_paths[i].empty()) {
            dest->hard_disk_images.images[i] = HardDiskImage::CreateForFile(src.hard_disk_dat_paths[i], &logs);
            if (!dest->hard_disk_images.images[i]) {
                any_hard_disk_failures = true;
                // (but carry on, to note any additional failures)
            }
        }
    }
    if (any_hard_disk_failures) {
        return false;
    }

    return true;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

// This is a bit stupid, but not a very common occurrence.
//
// Also, PCs are fast...
void BeebLoadedConfig::ReuseROMs(const BeebLoadedConfig &oth) {
    if (!!this->os && !!oth.os) {
        if (this->os->size() == oth.os->size()) {
            if (std::equal(this->os->begin(), this->os->end(), oth.os->begin())) {
                this->os = oth.os;
            }
        }
    }

    for (size_t i = 0; i < 16; ++i) {
        if (!!this->roms[i]) {
            for (size_t j = 0; j < 16; ++j) {
                if (!!oth.roms[j]) {
                    if (this->roms[i]->size() == oth.roms[j]->size()) {
                        if (std::equal(this->roms[i]->begin(), this->roms[i]->end(), oth.roms[j]->begin())) {
                            this->roms[i] = oth.roms[j];
                            break;
                        }
                    }
                }
            }
        }
    }
}
