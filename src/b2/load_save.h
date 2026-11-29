#ifndef HEADER_74221AA5C67346ECAD9C7B417B8ECE3C // -*- mode:c++ -*-
#define HEADER_74221AA5C67346ECAD9C7B417B8ECE3C

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

// Random grab bag of serialization bits and pieces.

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

#include <string>
#include <vector>
#include <stdio.h>

struct LogSet;
class Messages;
struct SDL_Surface;

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

std::string GetAssetPath(const std::string &f0);
std::string GetAssetPath(const std::string &f0, const std::string &f1);

// Set folder for config files explicitly. If never set, a system-specific
// default will be used.
void SetConfigFolder(std::string folder);

// Set folder for cache files explicitly. If never set, a system-specific
// default will be used.
void SetCacheFolder(std::string folder);

// Get path to user-specific config file. This will be stored
// somewhere persistent, that may follow the user around.
//
// Windows: APPDATA
// OS X: ~/Library/Application Support/IDENTIFIER/
// Linux: XDG_CONFIG_HOME
std::string GetConfigPath(const std::string &path);

// Get path to user-specific cache file. This will stick around,
// probably.
//
// Windows: LOCALAPPDATA
// OS X: ~/Library/Caches/IDENTIFIER
// Linux: XDG_CACHE_HOME (but do see: https://wiki.debian.org/XDGBaseDirectorySpecification#state)
std::string GetCachePath(const std::string &path);

// Get actual file name of b2 config file.
std::string GetConfigFileName();

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

// File names are assumed to be UTF-8.

bool SaveSDLSurface(SDL_Surface *surface, const std::string &path, const LogSet &logs);

// Result must be freed with free.
//
// Used by the macOS copy-to-clipboard routine (as it can directly consume data allocated with malloc).
unsigned char *SaveSDLSurfaceToPNGData(SDL_Surface *surface, size_t *png_size_ptr, const LogSet &logs);

bool SaveSDLSurfaceToPNGData(std::vector<uint8_t> *png_data, SDL_Surface *surface, const LogSet &logs);

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

std::string GetHexStringFromData(const std::vector<uint8_t> &data);
bool GetDataFromHexString(std::vector<uint8_t> *data, const std::string &str);

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

void AddDefaultBeebKeymaps();
void AddDefaultBeebConfigs(bool force);
void EnsureDefaultBeebKeymapsAvailable();

// bool LoadGlobalConfig(std::vector<char> *data,
//                       Messages *messages);

// std::string SaveGlobalConfig();

bool LoadGlobalConfig(bool use_rapidjson, Messages *messages);
bool SaveGlobalConfig(bool use_rapidjson, Messages *messages);

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

#if SYSTEM_OSX

// These don't do any JSON stuff, but they're kind of load/save
// related, and they do need to go somewhere...

// C++-friendly wrappers around [NSWindow saveFrameUsingName] and
// [NSWindow setFrameUsingName].
void SaveCocoaFrameUsingName(void *nswindow, const std::string &name);
bool SetCocoaFrameUsingName(void *nswindow, const std::string &name);

#endif

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

#endif
