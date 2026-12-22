#pragma once
// Virtual FAT32 SDHC folder sync (host storage layer).
// Packs a host directory into a standard MBR + FAT32 (32 KiB clusters, VFAT LFN) sparse disk image
// for console::SdCard, and extracts any files written or deleted by the console back to the host folder.
#include <string>

namespace host::storage {

// Packs `folderPath` into a newly created MBR + FAT32 image at `imagePath` (minimum 4 GiB SDHC,
// sparse on Windows NTFS so unused sectors consume zero disk space).
bool PackFolderToFat32(const std::string& folderPath, const std::string& imagePath, std::string& error);

// Reads the FAT32 filesystem inside `imagePath` and syncs any new, modified, or deleted files and
// subdirectories back into `folderPath`.
bool SyncFat32ToFolder(const std::string& imagePath, const std::string& folderPath, std::string& error);

} // namespace host::storage
