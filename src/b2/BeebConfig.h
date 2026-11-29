#ifndef HEADER_DE3F3F401AB041929180F37C8DEFC129 // -*- mode:c++ -*-
#define HEADER_DE3F3F401AB041929180F37C8DEFC129

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

#include "json.h"
#include <string>
#include <memory>
#include <array>
#include <vector>
#include "roms.h"
#include <beeb/BBCMicroParasiteType.h>
#include <beeb/type.h>
#include <beeb/scsi.h>

#include <shared/enum_decl.h>
#include "BeebConfig.inl"
#include <shared/enum_end.h>

class BBCMicro;
class Messages;
class DiscInterface;

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

// The BeebConfig holds all the config info that gets saved to the
// JSON config file.

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

struct BeebConfigArguments {
    // Multi-OS bank to use. Applies when OS type is multi-OS.
    //
    // TODO: this should probably be a std::optional...
    int multi_os_bank = -1;

    // Has value only when external parasite.
    std::optional<bool> external_parasite_enabled;
};

// Doesn't curently get serialised - but maybe that'd actually be useful?
//NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(BeebConfigArguments, multi_os_bank);

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

class BeebConfig {
  public:
    struct ROM {
        const BeebROM *standard_rom = nullptr;
        std::string file_name;
    };

    struct SidewaysROM : public ROM {
        bool writeable = false;

        // If this ROM is a standard ROM, the standard ROM's type takes
        // priority.
        ROMType type = ROMType_16KB;

        ROMType GetROMType() const;
    };

    struct MMFSConfig {
        std::string image_path;
        bool debug = false;
    };

    std::string name;

    // Late addition, so can be empty.
    //
    // (Not generally visible to the UI, but will be used to fill out the
    // base_default_config field when exporting an ApiConfigArgs.)
    std::string base_default_config_name;

    Enum<BBCMicroTypeID> type_id{BBCMicroTypeID_B};
    ROM os;
    std::array<SidewaysROM, 16> roms;

    // TODO: there might be a more data-driven arrangement hiding in here
    // somewhere. But with only 2 copro types, it hangs together well enough.
    ROM parasite_os_external_3MHz_65c02;
    ROM parasite_os_master_turbo;

    //uint8_t keyboard_links = 0;//TODO?
    const DiscInterface *disc_interface = nullptr;
    static constexpr bool DEFAULT_VIDEO_NULA = true;
    bool video_nula = DEFAULT_VIDEO_NULA;
    bool ext_mem = false;
    bool beeblink = false;
    bool adji = false;
    uint8_t adji_dip_switches = 0;
    Enum<BeebConfigNVRAMType> nvram_type{BeebConfigNVRAMType_Unknown};
    std::vector<uint8_t> nvram;
    bool mouse = false;
    bool rom_board = true;

    // Only applicable if serial hardware is optional for the model in question.
    // Ignored otherwise, and nerial hardware will be forcibly present/not
    // present.
    bool serial = false;

    Enum<BBCMicroParasiteType> parasite_type{BBCMicroParasiteType_None};

    uint32_t feature_flags = 0; //combination of BeebConfigFeatureFlag

    Enum<OSROMType> os_rom_type{OSROMType_16KB};

    bool scsi = false;
    std::array<std::string, NUM_HARD_DISKS> hard_disk_dat_paths;

    // MMFS - memory-mapped filing system (additional hardware)
    bool mmfs_enabled = false;
    MMFSConfig mmfs_config;

    // If set, extra debugging hardware.
    bool extra_debugging_hardware = false;

    void ResetNVRAM();

    bool IsUsable() const;
    const nlohmann::json *GetJSONData() const;
    void SetJSONData(nlohmann::json json_data);

  protected:
  private:
    // The JSON data for this config.
    nlohmann::json m_json_data;
};

void to_json(nlohmann::json &j, const BeebConfig::SidewaysROM &rom);
void to_json(nlohmann::json &j, const BeebConfig::ROM &rom);
void from_json(const nlohmann::json &j, BeebConfig::SidewaysROM &rom);
void from_json(const nlohmann::json &j, BeebConfig::ROM &rom);

// This only handles some of the BeebConfig properties. The remainder are dealt
// with manually, for one reason or another (usually name mismatches or
// inconvenient schema).
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(BeebConfig::MMFSConfig, image_path, debug);
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(BeebConfig,
                                                name,
                                                base_default_config_name,
                                                video_nula,
                                                ext_mem,
                                                beeblink,
                                                adji,
                                                adji_dip_switches,
                                                nvram_type,
                                                mouse,
                                                parasite_type,
                                                os_rom_type,
                                                rom_board,
                                                serial,
                                                scsi,
                                                hard_disk_dat_paths,
                                                mmfs_enabled,
                                                mmfs_config,
                                                extra_debugging_hardware,
                                                roms,
                                                parasite_os_external_3MHz_65c02,
                                                parasite_os_master_turbo,
                                                os);

void InitDefaultBeebConfigs();

size_t GetNumDefaultBeebConfigs();
const BeebConfig *GetDefaultBeebConfigByIndex(size_t index);

std::vector<uint8_t> GetDefaultMaster128NVRAM();
std::vector<uint8_t> GetDefaultMasterCompactNVRAM();

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

// The BeebLoadedConfig holds the actual data for a BeebConfig.
//
// For each BeebLoadedConfig::ROM: if the corresponding
// BeebConfig::ROM's writeable flag is false, contents must be
// non-null, and it points to the data to be used for that ROM by all
// BBCMicro objects referring to it.
//
// Otherwise (writeable is true), if contents is non-null, it's the
// initial data to be used for that sideways RAM bank, else the
// sideways RAM bank is initially all zero.

class BeebLoadedConfig {
  public:
    BeebConfig config;
    BeebConfigArguments arguments;

    std::shared_ptr<const std::array<uint8_t, 16384>> os;
    std::shared_ptr<const std::vector<uint8_t>> roms[16];

    // There's 2 possible parasite OS settings - but there's only one actual
    // loaded ROM, as there's only one parasite active at a time.
    std::shared_ptr<const std::array<uint8_t, 4096>> parasite_os;
    HardDiskImageSet hard_disk_images;

    static bool Load(BeebLoadedConfig *loaded_config, const BeebConfig &config, const BeebConfigArguments &arguments, const LogSet &logs);

    void ReuseROMs(const BeebLoadedConfig &oth);

  protected:
  private:
};

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

#endif
