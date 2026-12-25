// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <bit>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include <boost/algorithm/string/find.hpp>
#include <fmt/ranges.h>

#include "common/fs/file.h"
#include "common/fs/file_lock.h"
#include "common/fs/fs.h"
#include "common/fs/fs_types.h"
#include "common/fs/path_util.h"
#include "common/fs/symlink.h"
#include "common/settings.h"
#include "common/string_util.h"
#include "core/file_sys/savedata_factory.h"
#include "core/hle/service/acc/profile_manager.h"

namespace Service::Account {

namespace FS = Common::FS;
using Common::UUID;

struct UserRaw {
    UUID uuid{};
    UUID uuid2{};
    u64 timestamp{};
    ProfileUsername username{};
    UserData extra_data{};
};
static_assert(sizeof(UserRaw) == 0xC8, "UserRaw has incorrect size.");

struct ProfileDataRaw {
    INSERT_PADDING_BYTES(0x10);
    std::array<UserRaw, MAX_USERS> users{};
};

static_assert(sizeof(ProfileDataRaw) == 0x650, "ProfileDataRaw has incorrect size.");

// TODO(ogniK): Get actual error codes
constexpr Result ERROR_TOO_MANY_USERS(ErrorModule::Account, u32(-1));
constexpr Result ERROR_USER_ALREADY_EXISTS(ErrorModule::Account, u32(-2));
constexpr Result ERROR_ARGUMENT_IS_NULL(ErrorModule::Account, 20);

constexpr char ACC_SAVE_AVATORS_BASE_PATH[] = "system/save/8000000000000010/su/avators";

namespace {

std::filesystem::path ProfilesFilePath() {
    return FS::GetEdenPath(FS::EdenPath::NANDDir) / ACC_SAVE_AVATORS_BASE_PATH / "profiles.dat";
}

/// When a save folder's newest file was written; nothing if it holds no saves: empty folders and
/// the size file of a save that was never filled (GetSaveDataSizeFileName). What cannot be read
/// counts as a save.
std::optional<std::filesystem::file_time_type> NewestSave(const std::filesystem::path& folder) {
    namespace fs = std::filesystem;
    std::optional<fs::file_time_type> newest;
    try {
        for (const auto& file : fs::recursive_directory_iterator(folder)) {
            const bool symlink = FS::IsSymlink(file.path());
            if (!symlink && (file.is_directory() ||
                             file.path().filename() == FileSys::GetSaveDataSizeFileName())) {
                continue;
            }
            std::error_code error;
            const auto time = fs::last_write_time(file.path(), error);
            newest = std::max(newest.value_or(fs::file_time_type::min()),
                              error ? fs::file_time_type::min() : time);
        }
    } catch (const fs::filesystem_error&) {
        return newest.value_or(fs::file_time_type::min());
    }
    return newest;
}

/// The two places of the users' saves (SaveDataFactory::GetFullPath), in the save folder the player
/// chose: the usual one, and the newer one that is used when a save is there.
std::filesystem::path UserSavesPath(bool newer) {
    // TODO: fetch save_id programmatically
    return FS::GetEdenPath(FS::EdenPath::SaveDir) / "user/save" /
           (newer ? "account" : "0000000000000000");
}

struct SaveFolder {
    std::filesystem::path path;
    UUID user;
};

/// The user a save folder is named after: the ID's two halves, the high one first, or in the
/// newer place its bytes in order.
UUID UserOfFolder(const std::string& name, bool newer) {
    if (newer) {
        return UUID{std::string_view{name}};
    }
    u128 id{};
    std::from_chars(name.data(), name.data() + 16, id[1], 16);
    std::from_chars(name.data() + 16, name.data() + 32, id[0], 16);
    return UUID{std::bit_cast<std::array<u8, 16>>(id)};
}

void AddSaveFolders(std::vector<SaveFolder>& folders, bool newer) {
    const auto path = UserSavesPath(newer);
    if (!FS::Exists(path)) {
        return;
    }
    FS::IterateDirEntries(
        path,
        [&folders, newer](const std::filesystem::directory_entry& entry) -> bool {
            const std::string name = FS::PathToUTF8String(entry.path().filename());

            // Only a user ID names a profile folder here. Anything else, such as a title folder
            // copied in by hand, is not reported.
            const auto is_hex = [](char c) {
                return std::isxdigit(static_cast<unsigned char>(c)) != 0;
            };
            if (name.size() != 32 || !std::ranges::all_of(name, is_hex)) {
                // Most often a title's save folder copied in one level too high: say where it is,
                // as the game won't find it there.
                LOG_WARNING(Service_ACC, "Ignoring {} in the user saves: not a user ID folder",
                            FS::PathToUTF8String(entry.path()));
                return true;
            }
            // The saves that belong to no user, but to the whole system
            if (name.find_first_not_of('0') != std::string::npos) {
                folders.push_back({entry.path(), UserOfFolder(name, newer)});
            }
            return true;
        },
        FS::DirEntryFilter::Directory);
}

std::vector<SaveFolder> UserSaveFolders() {
    std::vector<SaveFolder> folders;
    AddSaveFolders(folders, false);
    AddSaveFolders(folders, true);
    return folders;
}

/// IDs for users that are made up: the same ones for everything that reads the list in this
/// session, also when it cannot be saved.
const std::array<UUID, MAX_USERS>& SessionUsers() {
    static const auto ids = [] {
        std::array<UUID, MAX_USERS> made;
        std::ranges::generate(made, [] { return UUID::MakeRandom(); });
        return made;
    }();
    return ids;
}

/// Whether two files were both read to their end and hold the same bytes
bool SameBytes(const std::filesystem::path& first, const std::filesystem::path& second) {
    std::error_code error;
    const auto size = std::filesystem::file_size(first, error);
    if (error || std::filesystem::file_size(second, error) != size || error) {
        return false;
    }
    const FS::IOFile files[]{FS::IOFile{first, FS::FileAccessMode::Read},
                             FS::IOFile{second, FS::FileAccessMode::Read}};
    if (!files[0].IsOpen() || !files[1].IsOpen()) {
        return false;
    }
    std::array<std::array<u8, 0x1000>, 2> bytes;
    for (std::uintmax_t left = size; left != 0;) {
        const auto count = static_cast<std::size_t>(std::min<std::uintmax_t>(left, 0x1000));
        if (files[0].ReadSpan(std::span{bytes[0]}.first(count)) != count ||
            files[1].ReadSpan(std::span{bytes[1]}.first(count)) != count ||
            std::memcmp(bytes[0].data(), bytes[1].data(), count) != 0) {
            return false;
        }
        left -= count;
    }
    return true;
}

/// Copies a profiles.dat without users to a new file beside it, under the next free name. One that
/// then cannot be replaced is read again and again: a copy with the same bytes is enough. Only with
/// the list's lock.
bool KeepAside() {
    namespace fs = std::filesystem;
    const auto list = ProfilesFilePath();
    std::error_code error;
    if (fs::status(list, error).type() == fs::file_type::not_found) {
        return true;
    }
    for (int i = 1; i < 100; ++i) {
        auto path = list;
        path += i == 1 ? std::string{".damaged"} : fmt::format(".damaged{}", i);
        const auto type = fs::symlink_status(path, error).type();
        if (type == fs::file_type::regular && SameBytes(list, path)) {
            return true;
        }
        if (type != fs::file_type::not_found) {
            continue; // taken, by whatever it is
        }
        if (!fs::copy_file(list, path, error)) {
            LOG_ERROR(Service_ACC, "The damaged profiles.dat cannot be copied: {}",
                      error.message());
            if (error != std::errc::file_exists) {
                fs::remove(path, error); // what there is of the copy
            }
            return false;
        }
        LOG_WARNING(Service_ACC, "The damaged profiles.dat is kept as {}",
                    FS::PathToUTF8String(path));
        return true;
    }
    return false;
}

/// Makes the folder of profiles.dat. A file where it has to be, as in a console's own storage, is
/// moved aside, not removed.
bool MakeProfilesFolder() {
    const auto raw_path(FS::GetEdenPath(FS::EdenPath::NANDDir) / "system/save/8000000000000010");
    if (FS::IsFile(raw_path)) {
        auto kept_path = raw_path;
        kept_path += ".old";
        for (int i = 2; FS::Exists(kept_path) && i < 100; ++i) {
            kept_path = raw_path;
            kept_path += fmt::format(".old{}", i);
        }
        // (Another instance may have just done it.)
        if (!FS::RenameFile(raw_path, kept_path) && FS::IsFile(raw_path)) {
            LOG_ERROR(Service_ACC, "{} is in the way of profiles.dat and cannot be renamed.",
                      FS::PathToUTF8String(raw_path));
            return false;
        }
    }
    const auto path = ProfilesFilePath();
    if (!FS::CreateParentDirs(path) && !FS::IsDir(path.parent_path())) {
        LOG_WARNING(Service_ACC, "Failed to create full path of profiles.dat. Create the directory "
                                 "nand/system/save/8000000000000010/su/avators to mitigate this "
                                 "issue.");
        return false;
    }
    return true;
}

/// The users that have saves, the one played last first
std::vector<UUID> UsersWithSaves() {
    std::vector<std::pair<std::filesystem::file_time_type, UUID>> found;
    for (const auto& folder : UserSaveFolders()) {
        if (const auto newest = NewestSave(folder.path)) {
            found.emplace_back(*newest, folder.user);
        }
    }
    std::ranges::stable_sort(found, std::ranges::greater{},
                             [](const auto& entry) { return entry.first; });
    std::vector<UUID> users;
    for (const auto& [time, user] : found) {
        users.push_back(user);
    }
    return users;
}

} // Anonymous namespace

ProfileManager::ProfileManager() {
    ParseUserSaveFile();
    RecoverUsers();

    auto current =
        std::clamp<int>(static_cast<s32>(Settings::values.current_user), 0, MAX_USERS - 1);

    // If user index don't exist. Load the first user and change the active user
    if (!UserExistsIndex(current)) {
        current = 0;
        Settings::values.current_user = 0;
    }

    OpenUser(*GetUser(current));
}

ProfileManager::~ProfileManager() = default;

/// After a users creation it needs to be "registered" to the system. AddToProfiles handles the
/// internal management of the users profiles
std::optional<std::size_t> ProfileManager::AddToProfiles(const ProfileInfo& profile) {
    if (user_count >= MAX_USERS) {
        return std::nullopt;
    }
    profiles[user_count] = profile;
    return user_count++;
}

/// Deletes a specific profile based on it's profile index
bool ProfileManager::RemoveProfileAtIndex(std::size_t index) {
    if (index >= MAX_USERS || index >= user_count) {
        return false;
    }

    profiles[index] = ProfileInfo{};
    std::stable_partition(profiles.begin(), profiles.end(),
                          [](const ProfileInfo& profile) { return profile.user_uuid.IsValid(); });

    is_save_needed = true;
    WriteUserSaveFile();

    return true;
}

void ProfileManager::RemoveAllProfiles()
{
    user_count = 0;
    profiles = {};
}

/// Helper function to register a user to the system
Result ProfileManager::AddUser(const ProfileInfo& user) {
    if (!AddToProfiles(user)) {
        return ERROR_TOO_MANY_USERS;
    }
    return ResultSuccess;
}

/// Create a new user on the system. If the uuid of the user already exists, the user is not
/// created.
Result ProfileManager::CreateNewUser(UUID uuid, const ProfileUsername& username) {
    if (user_count == MAX_USERS) {
        return ERROR_TOO_MANY_USERS;
    }
    if (uuid.IsInvalid()) {
        return ERROR_ARGUMENT_IS_NULL;
    }
    if (username[0] == 0x0) {
        return ERROR_ARGUMENT_IS_NULL;
    }
    if (std::any_of(profiles.begin(), profiles.end(),
                    [&uuid](const ProfileInfo& profile) { return uuid == profile.user_uuid; })) {
        return ERROR_USER_ALREADY_EXISTS;
    }

    is_save_needed = true;

    return AddUser({
        .user_uuid = uuid,
        .username = username,
        .creation_time = 0,
        .data = {},
        .is_open = false,
    });
}

/// Creates a new user on the system. This function allows a much simpler method of registration
/// specifically by allowing an std::string for the username. This is required specifically since
/// we're loading a string straight from the config
Result ProfileManager::CreateNewUser(UUID uuid, const std::string& username) {
    ProfileUsername username_output{};

    if (username.size() > username_output.size()) {
        std::copy_n(username.begin(), username_output.size(), username_output.begin());
    } else {
        std::copy(username.begin(), username.end(), username_output.begin());
    }
    return CreateNewUser(uuid, username_output);
}

std::optional<UUID> ProfileManager::GetUser(std::size_t index) const {
    if (index >= MAX_USERS) {
        return std::nullopt;
    }

    return profiles[index].user_uuid;
}

/// Returns a users profile index based on their user id.
std::optional<std::size_t> ProfileManager::GetUserIndex(const UUID& uuid) const {
    if (uuid.IsInvalid()) {
        return std::nullopt;
    }

    const auto iter = std::find_if(profiles.begin(), profiles.end(),
                                   [&uuid](const ProfileInfo& p) { return p.user_uuid == uuid; });
    if (iter == profiles.end()) {
        return std::nullopt;
    }

    return static_cast<std::size_t>(std::distance(profiles.begin(), iter));
}

/// Returns a users profile index based on their profile
std::optional<std::size_t> ProfileManager::GetUserIndex(const ProfileInfo& user) const {
    return GetUserIndex(user.user_uuid);
}

/// Returns the first user profile seen based on username (which does not enforce uniqueness)
std::optional<std::size_t> ProfileManager::GetUserIndex(const std::string& username) const {
    const auto iter =
        std::find_if(profiles.begin(), profiles.end(), [&username](const ProfileInfo& p) {
            const std::string profile_username = Common::StringFromFixedZeroTerminatedBuffer(
                reinterpret_cast<const char*>(p.username.data()), p.username.size());

            return username.compare(profile_username) == 0;
        });
    if (iter == profiles.end()) {
        return std::nullopt;
    }

    return static_cast<std::size_t>(std::distance(profiles.begin(), iter));
}

/// Returns the data structure used by the switch when GetProfileBase is called on acc:*
bool ProfileManager::GetProfileBase(std::optional<std::size_t> index, ProfileBase& profile) const {
    if (!index || index >= MAX_USERS) {
        return false;
    }
    const auto& prof_info = profiles[*index];
    profile.user_uuid = prof_info.user_uuid;
    profile.username = prof_info.username;
    profile.timestamp = prof_info.creation_time;
    return true;
}

/// Returns the data structure used by the switch when GetProfileBase is called on acc:*
bool ProfileManager::GetProfileBase(UUID uuid, ProfileBase& profile) const {
    const auto idx = GetUserIndex(uuid);
    return GetProfileBase(idx, profile);
}

/// Returns the data structure used by the switch when GetProfileBase is called on acc:*
bool ProfileManager::GetProfileBase(const ProfileInfo& user, ProfileBase& profile) const {
    return GetProfileBase(user.user_uuid, profile);
}

/// Returns the current user count on the system. We keep a variable which tracks the count so we
/// don't have to loop the internal profile array every call.

std::size_t ProfileManager::GetUserCount() const {
    return user_count;
}

/// Lists the current "opened" users on the system. Users are typically not open until they sign
/// into something or pick a profile. As of right now users should all be open until qlaunch is
/// booting

std::size_t ProfileManager::GetOpenUserCount() const {
    return std::count_if(profiles.begin(), profiles.end(),
                         [](const ProfileInfo& p) { return p.is_open; });
}

/// Checks if a user id exists in our profile manager
bool ProfileManager::UserExists(UUID uuid) const {
    return GetUserIndex(uuid).has_value();
}

bool ProfileManager::UserExistsIndex(std::size_t index) const {
    if (index >= MAX_USERS) {
        return false;
    }
    return profiles[index].user_uuid.IsValid();
}

/// Opens a specific user
void ProfileManager::OpenUser(UUID uuid) {
    const auto idx = GetUserIndex(uuid);
    if (!idx) {
        return;
    }

    profiles[*idx].is_open = true;
    last_opened_user = uuid;
}

/// Closes a specific user
void ProfileManager::CloseUser(UUID uuid) {
    const auto idx = GetUserIndex(uuid);
    if (!idx) {
        return;
    }

    profiles[*idx].is_open = false;
}

/// Gets all valid user ids on the system
UserIDArray ProfileManager::GetAllUsers() const {
    UserIDArray output{};
    std::ranges::transform(profiles, output.begin(), [](const ProfileInfo& p) {
        return p.user_uuid;
    });
    return output;
}

/// Get all the open users on the system and zero out the rest of the data. This is specifically
/// needed for GetOpenUsers and we need to ensure the rest of the output buffer is zero'd out
UserIDArray ProfileManager::GetOpenUsers() const {
    UserIDArray output{};
    std::ranges::transform(profiles, output.begin(), [](const ProfileInfo& p) {
        if (p.is_open)
            return p.user_uuid;
        return Common::InvalidUUID;
    });
    std::stable_partition(output.begin(), output.end(),
                          [](const UUID& uuid) { return uuid.IsValid(); });
    return output;
}

/// Returns the last user which was opened
UUID ProfileManager::GetLastOpenedUser() const {
    return last_opened_user;
}

/// Gets the list of stored opened users.
UserIDArray ProfileManager::GetStoredOpenedUsers() const {
    UserIDArray output{};
    std::ranges::transform(stored_opened_profiles, output.begin(), [](const ProfileInfo& p) {
        if (p.is_open)
            return p.user_uuid;
        return Common::InvalidUUID;
    });
    std::stable_partition(output.begin(), output.end(),
                          [](const UUID& uuid) { return uuid.IsValid(); });
    return output;
}

/// Captures the opened users, which can be queried across process launches with
/// ListOpenContextStoredUsers.
void ProfileManager::StoreOpenedUsers() {
    size_t profile_index{};
    stored_opened_profiles = {};
    std::for_each(profiles.begin(), profiles.end(), [&](const auto& profile) {
        if (profile.is_open) {
            stored_opened_profiles[profile_index++] = profile;
        }
    });
}

/// Return the users profile base and the unknown arbitrary data.
bool ProfileManager::GetProfileBaseAndData(std::optional<std::size_t> index, ProfileBase& profile,
                                           UserData& data) const {
    if (GetProfileBase(index, profile)) {
        data = profiles[*index].data;
        return true;
    }
    return false;
}

/// Return the users profile base and the unknown arbitrary data.
bool ProfileManager::GetProfileBaseAndData(UUID uuid, ProfileBase& profile, UserData& data) const {
    const auto idx = GetUserIndex(uuid);
    return GetProfileBaseAndData(idx, profile, data);
}

/// Return the users profile base and the unknown arbitrary data.
bool ProfileManager::GetProfileBaseAndData(const ProfileInfo& user, ProfileBase& profile,
                                           UserData& data) const {
    return GetProfileBaseAndData(user.user_uuid, profile, data);
}

/// Returns if the system is allowing user registrations or not
bool ProfileManager::CanSystemRegisterUser() const {
    // TODO: Both games and applets can register users. Determine when this condition is not meet.
    return true;
}

bool ProfileManager::RemoveUser(UUID uuid) {
    const auto index = GetUserIndex(uuid);
    if (!index) {
        return false;
    }

    return RemoveProfileAtIndex(*index);
}

bool ProfileManager::SetProfileBase(UUID uuid, const ProfileBase& profile_new) {
    const auto index = GetUserIndex(uuid);
    if (!index || profile_new.user_uuid.IsInvalid()) {
        return false;
    }

    auto& profile = profiles[*index];
    profile.user_uuid = profile_new.user_uuid;
    profile.username = profile_new.username;
    profile.creation_time = profile_new.timestamp;

    is_save_needed = true;
    WriteUserSaveFile();

    return true;
}

bool ProfileManager::SetProfileBaseAndData(Common::UUID uuid, const ProfileBase& profile_new,
                                           const UserData& data_new) {
    const auto index = GetUserIndex(uuid);
    if (index.has_value() && SetProfileBase(uuid, profile_new)) {
        profiles[*index].data = data_new;
        is_save_needed = true;
        WriteUserSaveFile();
        return true;
    } else {
        LOG_ERROR(Service_ACC, "Failed to set profile base and data for user with UUID: {}",
                  uuid.RawString());
    }
    return false;
}

void ProfileManager::ParseUserSaveFile() {
    const auto save_path(FS::GetEdenPath(FS::EdenPath::NANDDir) / ACC_SAVE_AVATORS_BASE_PATH /
                         "profiles.dat");

    FS::IOFile save(save_path, FS::FileAccessMode::Read, FS::FileType::BinaryFile);
    // Another instance may be replacing the file, or a virus scanner reading it: wait a moment.
    for (int attempt = 1; !save.IsOpen() && attempt < 10 && FS::Exists(save_path); ++attempt) {
        std::this_thread::sleep_for(std::chrono::milliseconds{20});
        save.Open(save_path, FS::FileAccessMode::Read, FS::FileType::BinaryFile);
    }

    unreadable = !save.IsOpen() && FS::Exists(save_path);
    if (unreadable) {
        // A new user written over it would take every save's owner away.
        LOG_ERROR(Service_ACC, "profiles.dat cannot be opened: it is left as it is, and changes to "
                               "the users are not saved until it can be read.");
        return;
    }
    if (!save.IsOpen()) {
        LOG_WARNING(Service_ACC, "Failed to load profile data from save data... Generating new "
                                 "user 'Headchii' with random UUID.");
        return;
    }

    ProfileDataRaw data;
    if (!save.ReadObject(data)) {
        LOG_WARNING(Service_ACC, "profiles.dat is smaller than expected... Generating new user "
                                 "'Headchii' with random UUID.");
        return;
    }

    for (const auto& user : data.users) {
        if (user.uuid.IsInvalid()) {
            continue;
        }

        AddUser({
            .user_uuid = user.uuid,
            .username = user.username,
            .creation_time = user.timestamp,
            .data = user.extra_data,
            .is_open = false,
        });
    }

    std::stable_partition(profiles.begin(), profiles.end(),
                          [](const ProfileInfo& profile) { return profile.user_uuid.IsValid(); });
}

void ProfileManager::RecoverUsers() {
    if (user_count != 0) {
        return;
    }
    // Another instance may be doing the same: only the first makes the users, the next reads them.
    std::optional<FS::FileLock> lock;
    if (!unreadable && MakeProfilesFolder()) {
        auto lock_path = ProfilesFilePath();
        lock_path += ".lock";
        lock.emplace(lock_path, std::chrono::milliseconds{2000}); // it takes milliseconds
        ParseUserSaveFile();
        if (user_count != 0) {
            return;
        }
    }

    for (const UUID& uuid : UsersWithSaves()) {
        if (UserExists(uuid)) {
            continue; // with saves in both places
        }
        const std::string name =
            user_count == 0 ? "Headchii" : fmt::format("Headchii {}", user_count + 1);
        if (CreateNewUser(uuid, name).IsError()) {
            LOG_ERROR(Service_ACC, "No room for the user of the saves of {}", uuid.RawString());
            continue;
        }
        LOG_WARNING(Service_ACC, "User '{}' is taken back from the saves of {}", name,
                    uuid.RawString());
    }
    if (user_count == 0) {
        CreateNewUser(SessionUsers()[0], "Headchii");
    }

    if (!unreadable && lock && lock->Held() && KeepAside()) {
        WriteUserSaveFile();
        if (!is_save_needed) {
            Settings::values.current_user = 0; // the one played last
            return;
        }
    }
    if (!unreadable) {
        LOG_ERROR(Service_ACC, "The new profiles.dat cannot be saved, so its users are temporary.");
        unreadable = true;
    }

    // The choice stays for the list on the disk. The one played last goes to that place, so that
    // everything that reads the list in this session comes to the same player.
    const auto chosen = static_cast<std::size_t>(
        std::clamp<int>(static_cast<s32>(Settings::values.current_user), 0, MAX_USERS - 1));
    for (const UUID& uuid : SessionUsers()) {
        if (user_count > chosen) {
            break;
        }
        CreateNewUser(uuid, fmt::format("Headchii {}", user_count + 1));
    }
    std::swap(profiles[0], profiles[chosen]);
}

void ProfileManager::WriteUserSaveFile() {
    if (!is_save_needed) {
        return;
    }
    if (unreadable) {
        LOG_ERROR(Service_ACC, "profiles.dat could not be read before, so it is not written.");
        return;
    }

    ProfileDataRaw raw{};

    for (std::size_t i = 0; i < MAX_USERS; ++i) {
        raw.users[i] = {
            .uuid = profiles[i].user_uuid,
            .uuid2 = profiles[i].user_uuid,
            .timestamp = profiles[i].creation_time,
            .username = profiles[i].username,
            .extra_data = profiles[i].data,
        };
    }

    const auto raw_path(FS::GetEdenPath(FS::EdenPath::NANDDir) / "system/save/8000000000000010");
    if (FS::IsFile(raw_path) && !FS::RemoveFile(raw_path)) {
        return;
    }

    const auto save_path(FS::GetEdenPath(FS::EdenPath::NANDDir) / ACC_SAVE_AVATORS_BASE_PATH /
                         "profiles.dat");

    LOG_INFO(Service_ACC, "Writing profiles.dat to {}", Common::FS::PathToUTF8String(save_path));

    if (!FS::CreateParentDirs(save_path)) {
        LOG_WARNING(Service_ACC, "Failed to create full path of profiles.dat. Create the directory "
                                 "nand/system/save/8000000000000010/su/avators to mitigate this "
                                 "issue.");
        return;
    }

    // Beside the old file first, which it then replaces: removed before the new one was written, a
    // crash, a power cut or a full disk left no users, and the next start made a new one that
    // owns none of the saves.
    if (!FS::ReplaceFileContents(
            save_path, std::string_view{reinterpret_cast<const char*>(&raw), sizeof(raw)})) {
        LOG_WARNING(Service_ACC, "Failed to write save data to file... No changes to user data "
                                 "made in current session will be saved.");
        return;
    }

    is_save_needed = false;
}

void ProfileManager::ResetUserSaveFile()
{
    RemoveAllProfiles();
    ParseUserSaveFile();
    RecoverUsers();
}

std::vector<UUID> ProfileManager::FindExistingProfileUUIDs()
{
    std::vector<UUID> uuids;
    for (const ProfileInfo& p : profiles) {
        auto uuid = p.user_uuid;
        if (!uuid.IsInvalid()) {
            uuids.emplace_back(uuid);
        }
    }

    return uuids;
}

std::vector<std::string> ProfileManager::FindExistingProfileStrings()
{
    std::vector<UUID> uuids = FindExistingProfileUUIDs();
    std::vector<std::string> uuid_strings;

    for (const UUID &uuid : uuids) {
        auto user_id = uuid.AsU128();
        uuid_strings.emplace_back(fmt::format("{:016X}{:016X}", user_id[1], user_id[0]));
    }

    return uuid_strings;
}

std::vector<std::string> ProfileManager::FindGoodProfiles()
{
    namespace fs = std::filesystem;

    std::vector<std::string> good_uuids;

    const auto path = Common::FS::GetEdenPath(Common::FS::EdenPath::NANDDir)
                      / "user/save/0000000000000000";

    // some exceptions, e.g. the "system" profile
    static constexpr const std::array<const char* const, 1> EXCEPTION_UUIDS
        = {"00000000000000000000000000000000"};

    for (const char *const uuid : EXCEPTION_UUIDS) {
        if (fs::exists(path / uuid))
            good_uuids.emplace_back(uuid);
    }

    auto existing = FindExistingProfileStrings();
    good_uuids.insert(good_uuids.end(), existing.begin(), existing.end());

    return good_uuids;
}

std::vector<std::string> ProfileManager::FindOrphanedProfiles()
{
    // With the list unread, the folders of all its users would look like that.
    if (unreadable) {
        return {};
    }
    std::vector<std::string> orphaned_profiles;

    for (const auto& folder : UserSaveFolders()) {
        // Saves of a user that profiles.dat doesn't have are for the player to look at. Folders
        // without saves are left alone: nothing in the save folder is ever removed from here.
        if (!UserExists(folder.user) && NewestSave(folder.path)) {
            const bool newer = folder.path.parent_path() == UserSavesPath(true);
            orphaned_profiles.emplace_back((newer ? "account/" : "") +
                                           FS::PathToUTF8String(folder.path.filename()));
        }
    }

    return orphaned_profiles;
}

void ProfileManager::SetUserPosition(u64 position, Common::UUID uuid) {
    auto idxOpt = GetUserIndex(uuid);
    if (!idxOpt)
        return;

    size_t oldIdx = *idxOpt;
    if (position >= user_count || position == oldIdx)
        return;

    ProfileInfo moving = profiles[oldIdx];

    if (position < oldIdx) {
        for (size_t i = oldIdx; i > position; --i)
            profiles[i] = profiles[i - 1];
    } else {
        for (size_t i = oldIdx; i < position; ++i)
            profiles[i] = profiles[i + 1];
    }

    profiles[position] = std::move(moving);

    is_save_needed = true;
    WriteUserSaveFile();
}


}; // namespace Service::Account
