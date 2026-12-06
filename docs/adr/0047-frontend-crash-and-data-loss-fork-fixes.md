# 0047: Frontend crash and data-loss fixes from the fork scan

Date: 2026-12-06
Status: Accepted

## Context

Item-24 batch A16 covers nine fork-scan commits addressing frontend crashes, save and profile data
loss, mod-folder deletion, Album PNG screenshot decoding, non-ASCII input profile paths, and CPU
backend visibility:

1. **Unconditional NCE CPU backend listing (`0413ca25fe`)**:
   `ConfigurationShared::ComboboxEnumeration` (`src/qt_common/config/shared_translation.cpp`)
   unconditionally listed `CpuBackend::Nce` even on platforms where `HAS_NCE` is not compiled in
   (such as macOS and x86_64).
2. **Broken Album PNG decoding and memory leak (`63cde5321e`)**:
   `src/common/stb.h` defined only `STBI_ONLY_JPEG`, preventing `AlbumManager::LoadImage` from
   decoding the PNG screenshots that `AlbumManager::SaveImage` writes. In addition,
   `AlbumManager::LoadImage` (`src/core/hle/service/caps/caps_manager.cpp`) never called
   `stbi_image_free(dbi_image)`, leaking the full decoded RGBA image buffer on every load.
3. **Non-ASCII input profile paths on Windows (`be90b497d6`)**:
   `Config::Initialize` (`src/frontend_common/config.cpp`) for `ConfigType::InputProfile` and
   `ProfileExistsInFilesystem` (`src/yuzu/configuration/input_profiles.cpp`) appended narrow
   `std::string` filenames directly to `std::filesystem::path`, causing Windows builds to interpret
   UTF-8 profile names through the active ANSI code page and lose non-ASCII input profiles.
4. **Uncaught `filesystem_error` in data directory sizing (`c5a32db425`)**:
   `FrontendCommon::DataManager::DataDirSize` (`src/frontend_common/data_manager.cpp`) used the
   throwing overloads of `exists`, `recursive_directory_iterator`, and `file_size`. A file that
   vanished between directory enumeration and size measurement (or a dangling symlink or unreadable
   directory) threw out of the data dialog worker and terminated the process.
5. **Uncaught `filesystem_error` in data and firmware setup (`025bb00a4b`)**:
   `DataManager::GetDataDirString` (`src/frontend_common/data_manager.cpp`) called throwing
   `create_directories`, and `QtCommon::Content::UnzipFirmwareToTmp`
   (`src/qt_common/util/content.cpp`) called throwing `temp_directory_path()`, crashing when paths
   were read-only, blocked by a file, or pointed at an unusable temporary directory.
6. **Uncaught `filesystem_error` in mod install slots (`aadaf443e0`)**:
   `QtCommon::Mod::GetModFolders` and `QtCommon::Mod::ExtractMod` (`src/qt_common/util/mod.cpp`)
   performed directory scans, copies, renames, and temporary-path lookups without catching
   `std::filesystem::filesystem_error`, letting exceptions escape Qt slots.
7. **Destructive `remove_all` when naming an installed mod (`54a8242c76`)**:
   When naming a single-mod folder in `QtCommon::Mod::GetModFolders`, renaming the existing mod
   folder ran `fs::remove_all(new_path)` on the target name in `std_path.parent_path()`. Because
   "Install Mod Folder" points directly at a user-selected directory, naming the mod after a
   sibling user folder (or using a traversal path) permanently deleted user files.
8. **Non-atomic `profiles.dat` overwrite and loss on unreadable files (`351642968f`)**:
   `ProfileManager::WriteUserSaveFile` (`src/core/hle/service/acc/profile_manager.cpp`) unlinked
   `profiles.dat` before writing the replacement in place, so a crash or kill mid-write left
   `profiles.dat` missing or truncated. `ParseUserSaveFile` also treated any file it could not open
   the same as a brand-new NAND, creating a fresh random user, overwriting the existing
   `profiles.dat`, and causing `FindOrphanedProfiles` to flag every real user save as orphaned.
9. **Silent success on full-disk save writes (`dda0a75eef`)**:
   `FileSys::Fsa::IFile::DoWrite` (`src/core/file_sys/fsa/fs_i_file.h`) only soft-asserted on short
   writes and returned `ResultSuccess`, and `DoSetSize` ignored `backend->Resize`'s return value.
   `VfsDirectoryServiceWrapper::CreateFile` (`src/core/hle/service/filesystem/filesystem.cpp`) left
   behind a 0-byte file when `Resize` failed, and cross-directory `RenameFile` deleted the source
   even when the destination write failed. On POSIX hosts, `RealVfsFile::Write` also left small
   writes buffered in stdio, hiding `ENOSPC` until handle close.

## Decisions

- **Guard NCE behind `HAS_NCE`**: Keep `PAIR(CpuBackend, Nce, tr("NCE"))` under `#ifdef HAS_NCE`
  in `ComboboxEnumeration`.
- **Decode PNGs and free `stb_image` buffers**: Define `STBI_ONLY_PNG 1` alongside
  `STBI_ONLY_JPEG 1` in `src/common/stb.h` and call `stbi_image_free(dbi_image)` in
  `AlbumManager::LoadImage`.
- **Construct input profile paths from UTF-8 (`FS::ToU8String`)**: Match `PerGameConfig` in
  `Config::Initialize` and wrap the formatted `<name>.ini` component in `FS::ToU8String` in
  `ProfileExistsInFilesystem`.
- **Use `std::error_code` in frontend data/firmware helpers**: Switch `DataDirSize`,
  `GetDataDirString`, and `UnzipFirmwareToTmp` to non-throwing `std::filesystem` overloads so
  vanished entries, permission errors, and missing temp directories degrade cleanly.
- **Catch `filesystem_error` and prohibit destructive mod renames**: Split `GetModFoldersImpl` and
  `ExtractModImpl` behind `try`/`catch (const std::filesystem::filesystem_error&)` that report
  failures via `QtCommon::Frontend::Critical`. Remove `fs::remove_all(new_path)` from mod folder
  renaming, refuse any existing target (checking `fs::symlink_status` so dangling symlinks are also
  not clobbered), and reject path separators or `.`/`..` components in `IsSafeModFolderName` so
  manual-type staging cleanup (`fs::remove_all(mod_dir, ec)`) can only ever delete inside the
  temporary mod directory.
- **Atomic `profiles.dat` replacement and unreadable-file protection**: Track
  `user_save_file_read`, `user_save_file_locked`, and `user_save_file_damaged` in `ProfileManager`.
  Only `file_type::not_found` is treated as a new NAND. An existing file that cannot be opened (or
  is not a regular file) sets `user_save_file_locked`, skipping writes and returning empty from
  `FindOrphanedProfiles()`. A readable but truncated or userless file sets
  `user_save_file_damaged` and is renamed to `profiles.dat.unreadable` before writing. Normal
  writes go to `profiles.dat.tmp`, call `Commit()` and `Close()` (adapted for Orchid's `void
  IOFile::Close()`), and atomically replace `profiles.dat` via `std::filesystem::rename`, deleting
  `.tmp` on failure and preserving the previous `profiles.dat`.
- **Propagate disk-full save errors end-to-end**: Define `FileSys::ResultNotEnoughFreeSpace`
  (`ErrorModule::FS, 30`). Return `ResultNotEnoughFreeSpace` when growing a file fails and
  `ResultUnknown` for other write/resize failures in `Fsa::IFile::DoWrite` and `DoSetSize`. Delete
  newly created files whose initial `Resize` fails in `VfsDirectoryServiceWrapper::CreateFile`,
  preserve the source and clean up the failed destination in cross-directory `RenameFile`, and
  flush `RealVfsFile::Write` after `WriteSpan` so small buffered writes on a full filesystem report
  the failure immediately instead of succeeding into stdio buffers.

## Consequences

- Games see genuine FS errors (`ResultNotEnoughFreeSpace` / `ResultUnknown`) instead of false
  `ResultSuccess` when saving to a full host filesystem, and partial or empty save files are not
  left behind by failed creates or moves.
- Crashes or kills during profile writes leave either the old or the new `profiles.dat` intact;
  locked or unreadable profile files are never overwritten and never trigger false orphaned-save
  warnings.
- Mod installation and renaming never delete existing sibling or parent user folders and report
  filesystem errors via dialogs instead of aborting.
- Album decodes PNG screenshots cleanly without leaking decoded RGBA buffers on each load.
- Non-ASCII input profile names resolve via UTF-8 on Windows, and non-NCE builds do not list NCE.
