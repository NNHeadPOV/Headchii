// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <cstring>
#include <limits>
#include <optional>
#include <span>

#include "common/cityhash.h"
#include "common/fs/file.h"
#include "common/fs/fs.h"
#include "common/fs/fs_paths.h"
#include "common/fs/path_util.h"
#include "video_core/frame_gen/lossless_dll.h"
#include "video_core/frame_gen/lsfg_translate.h"

#ifdef HAS_LSFG4
#include <ff4/session.hpp>
#include <picosha2.h>
#endif

namespace VideoCore::FrameGen {

namespace {

constexpr u16 DOS_MAGIC = 0x5A4D;
constexpr u32 PE_SIGNATURE = 0x00004550;
constexpr u16 PE32_MAGIC = 0x010B;
constexpr u16 PE32_PLUS_MAGIC = 0x020B;

constexpr size_t DOS_LFANEW_OFFSET = 0x3C;
constexpr size_t COFF_HEADER_SIZE = 20;
constexpr size_t OPTIONAL_HEADER_SIZE_OFFSET = 16;
constexpr size_t SECTION_HEADER_SIZE = 40;
constexpr size_t DATA_DIRECTORY_ENTRY_SIZE = 8;
constexpr size_t DATA_DIRECTORY_OFFSET_PE32 = 96;
constexpr size_t DATA_DIRECTORY_OFFSET_PE32_PLUS = 112;
constexpr size_t RESOURCE_DATA_DIRECTORY_INDEX = 2;

// Each resource leaf searches the section table. Match the LSFG4 reader's section limit.
constexpr size_t MAX_PE_SECTIONS = 96;
constexpr size_t MAX_RESOURCE_ENTRIES = 16'384;
constexpr size_t RESOURCE_DIRECTORY_SIZE = 16;
constexpr size_t RESOURCE_NAMED_COUNT_OFFSET = 12;
constexpr size_t RESOURCE_ID_COUNT_OFFSET = 14;
constexpr size_t RESOURCE_ENTRY_SIZE = 8;
constexpr u32 RESOURCE_SUBDIRECTORY_FLAG = 0x80000000;
constexpr u32 RESOURCE_TYPE_RCDATA = 10;

constexpr u32 MIPMAPS_SHADER_ID = 255;
constexpr u32 GENERATE_SHADER_ID = 256;
constexpr u32 PERFORMANCE_SHADER_ID_FIRST = 280;
constexpr u32 PERFORMANCE_SHADER_ID_LAST = 302;

constexpr u32 CACHE_MAGIC = 0x4746534C;
constexpr u32 CACHE_VERSION = 4;

struct CacheHeader {
    u32 magic;
    u32 version;
    u64 source_size;
    u64 source_hash;
    u32 module_count;
    u32 variant;
};

struct Section {
    u32 virtual_address;
    u32 virtual_size;
    u32 raw_address;
    u32 raw_size;
};

struct ResourceEntry {
    u32 id;
    u32 offset;
    bool is_directory;
    bool is_named;
};

class ImageReader {
public:
    explicit ImageReader(std::span<const u8> image_) : image{image_} {}

    template <typename T>
    [[nodiscard]] bool Read(size_t offset, T& out_value) const {
        if (offset > image.size() || image.size() - offset < sizeof(T)) {
            return false;
        }
        std::memcpy(&out_value, image.data() + offset, sizeof(T));
        return true;
    }

    [[nodiscard]] bool Slice(size_t offset, size_t size, std::span<const u8>& out_slice) const {
        if (offset > image.size() || image.size() - offset < size) {
            return false;
        }
        out_slice = image.subspan(offset, size);
        return true;
    }

private:
    std::span<const u8> image;
};

[[nodiscard]] std::optional<size_t> FindPeHeader(const ImageReader& reader) {
    u16 dos_magic{};
    if (!reader.Read(0, dos_magic) || dos_magic != DOS_MAGIC) {
        return std::nullopt;
    }

    u32 pe_offset{};
    if (!reader.Read(DOS_LFANEW_OFFSET, pe_offset)) {
        return std::nullopt;
    }

    u32 pe_signature{};
    if (!reader.Read(pe_offset, pe_signature) || pe_signature != PE_SIGNATURE) {
        return std::nullopt;
    }

    return static_cast<size_t>(pe_offset);
}

[[nodiscard]] std::optional<size_t> FindDataDirectory(const ImageReader& reader,
                                                      size_t optional_header_offset) {
    u16 optional_magic{};
    if (!reader.Read(optional_header_offset, optional_magic)) {
        return std::nullopt;
    }

    switch (optional_magic) {
    case PE32_MAGIC:
        return optional_header_offset + DATA_DIRECTORY_OFFSET_PE32;
    case PE32_PLUS_MAGIC:
        return optional_header_offset + DATA_DIRECTORY_OFFSET_PE32_PLUS;
    default:
        return std::nullopt;
    }
}

[[nodiscard]] bool ReadSections(const ImageReader& reader, size_t pe_offset,
                                std::vector<Section>& out_sections) {
    u16 section_count{};
    u16 optional_header_size{};
    if (!reader.Read(pe_offset + 4 + 2, section_count) || section_count > MAX_PE_SECTIONS ||
        !reader.Read(pe_offset + 4 + OPTIONAL_HEADER_SIZE_OFFSET, optional_header_size)) {
        return false;
    }

    const size_t table_offset = pe_offset + 4 + COFF_HEADER_SIZE + optional_header_size;
    out_sections.reserve(section_count);
    for (size_t i = 0; i < section_count; ++i) {
        const size_t offset = table_offset + i * SECTION_HEADER_SIZE;
        Section section{};
        if (!reader.Read(offset + 8, section.virtual_size) ||
            !reader.Read(offset + 12, section.virtual_address) ||
            !reader.Read(offset + 16, section.raw_size) ||
            !reader.Read(offset + 20, section.raw_address)) {
            return false;
        }
        out_sections.push_back(section);
    }
    return true;
}

[[nodiscard]] std::optional<size_t> RvaToFileOffset(std::span<const Section> sections, u32 rva) {
    for (const Section& section : sections) {
        const u32 span = std::max(section.virtual_size, section.raw_size);
        if (span == 0 || rva < section.virtual_address) {
            continue;
        }
        const u32 relative = rva - section.virtual_address;
        if (relative < span) {
            return static_cast<size_t>(section.raw_address) + relative;
        }
    }
    return std::nullopt;
}

[[nodiscard]] bool ReadResourceEntries(const ImageReader& reader, size_t directory_offset,
                                       size_t& remaining_entries,
                                       std::vector<ResourceEntry>& out_entries) {
    u16 named_count{};
    u16 id_count{};
    if (!reader.Read(directory_offset + RESOURCE_NAMED_COUNT_OFFSET, named_count) ||
        !reader.Read(directory_offset + RESOURCE_ID_COUNT_OFFSET, id_count)) {
        return false;
    }

    const size_t total = size_t{named_count} + size_t{id_count};
    if (total > remaining_entries) {
        return false;
    }
    remaining_entries -= total;
    out_entries.clear();
    out_entries.reserve(total);
    for (size_t i = 0; i < total; ++i) {
        const size_t offset = directory_offset + RESOURCE_DIRECTORY_SIZE + i * RESOURCE_ENTRY_SIZE;
        u32 name{};
        u32 data{};
        if (!reader.Read(offset, name) || !reader.Read(offset + 4, data)) {
            return false;
        }
        out_entries.push_back(ResourceEntry{
            .id = name & ~RESOURCE_SUBDIRECTORY_FLAG,
            .offset = data & ~RESOURCE_SUBDIRECTORY_FLAG,
            .is_directory = (data & RESOURCE_SUBDIRECTORY_FLAG) != 0,
            .is_named = (name & RESOURCE_SUBDIRECTORY_FLAG) != 0,
        });
    }
    return true;
}

[[nodiscard]] bool ReadResourceLeaf(const ImageReader& reader, std::span<const Section> sections,
                                    size_t leaf_offset, std::span<const u8>& out_data) {
    u32 data_rva{};
    u32 data_size{};
    if (!reader.Read(leaf_offset, data_rva) || !reader.Read(leaf_offset + 4, data_size) ||
        data_size == 0) {
        return false;
    }

    const std::optional<size_t> data_offset = RvaToFileOffset(sections, data_rva);
    if (!data_offset) {
        return false;
    }
    return reader.Slice(*data_offset, data_size, out_data);
}

using ResourceSpans = std::map<u32, std::span<const u8>>;

[[nodiscard]] bool CollectRcData(const ImageReader& reader, std::span<const Section> sections,
                                 size_t resource_base, ResourceSpans& out_resources) {
    // A directory can be referenced more than once. Count every visit across all three levels.
    size_t remaining_entries = MAX_RESOURCE_ENTRIES;
    std::vector<ResourceEntry> type_entries;
    if (!ReadResourceEntries(reader, resource_base, remaining_entries, type_entries)) {
        return false;
    }

    for (const ResourceEntry& type_entry : type_entries) {
        if (type_entry.is_named || type_entry.id != RESOURCE_TYPE_RCDATA ||
            !type_entry.is_directory) {
            continue;
        }

        std::vector<ResourceEntry> name_entries;
        if (!ReadResourceEntries(reader, resource_base + type_entry.offset, remaining_entries,
                                 name_entries)) {
            return false;
        }

        for (const ResourceEntry& name_entry : name_entries) {
            if (name_entry.is_named || !name_entry.is_directory) {
                continue;
            }

            std::vector<ResourceEntry> language_entries;
            if (!ReadResourceEntries(reader, resource_base + name_entry.offset, remaining_entries,
                                     language_entries)) {
                return false;
            }

            for (const ResourceEntry& language_entry : language_entries) {
                if (language_entry.is_directory) {
                    continue;
                }
                std::span<const u8> data;
                if (!ReadResourceLeaf(reader, sections, resource_base + language_entry.offset,
                                      data)) {
                    continue;
                }
                out_resources.insert_or_assign(name_entry.id, data);
                break;
            }
        }
    }

    return true;
}

[[nodiscard]] std::vector<u32> PerformanceShaderIds() {
    std::vector<u32> ids{MIPMAPS_SHADER_ID, GENERATE_SHADER_ID};
    for (u32 id = PERFORMANCE_SHADER_ID_FIRST; id <= PERFORMANCE_SHADER_ID_LAST; ++id) {
        ids.push_back(id);
    }
    return ids;
}

template <typename Map>
[[nodiscard]] bool HasPerformanceShaders(const Map& resources) {
    const std::vector<u32> ids = PerformanceShaderIds();
    return std::ranges::all_of(ids, [&](u32 id) { return resources.contains(id); });
}

constexpr u32 ShaderOffset(ShaderVariant variant) {
    switch (variant) {
    case ShaderVariant::NativeFp16:
        return PerformanceShader::NATIVE_FP16_OFFSET;
    case ShaderVariant::NativeFp32:
        return PerformanceShader::NATIVE_FP32_OFFSET;
    case ShaderVariant::ClassicDxbc:
        return 0;
    }
    return 0;
}

[[nodiscard]] bool HasNativeShaders(const ResourceSpans& resources, ShaderVariant variant) {
    const u32 offset = ShaderOffset(variant);
    return std::ranges::all_of(PerformanceShaderIds(), [&](u32 id) {
        const auto hit = resources.find(id + offset);
        return hit != resources.end() && IsSpirvModule(hit->second);
    });
}

#ifdef HAS_LSFG4
// Only translate the verified 3.1 performance set. Updates to unrelated resources, including
// 4.0, do not invalidate it. Frame each payload with its little-endian byte length.
[[nodiscard]] bool HasClassicDxbc(const ResourceSpans& resources) {
    picosha2::hash256_one_by_one hash;
    for (const u32 id : PerformanceShaderIds()) {
        const auto it = resources.find(id);
        if (it == resources.end() || it->second.size() > 1024 * 1024) {
            return false;
        }
        const auto data = it->second;
        const auto size = static_cast<u32>(data.size());
        const std::array<u8, 4> length{static_cast<u8>(size), static_cast<u8>(size >> 8),
                                       static_cast<u8>(size >> 16), static_cast<u8>(size >> 24)};
        hash.process(length.begin(), length.end());
        hash.process(data.begin(), data.end());
    }
    hash.finish();
    return picosha2::get_hash_hex_string(hash) ==
           "9e1ea0806a2fc02260073af99d752cd53dd71aa646fb1a8db1d8ad272556e0ad";
}
#endif

[[nodiscard]] LosslessStatus TranslateAll(const ResourceSpans& resources, ShaderVariant variant,
                                          ShaderModules& out_modules) {
    const u32 offset = ShaderOffset(variant);
    auto convert = AdoptSpirvModule;
#ifdef HAS_LSFG4
    if (variant == ShaderVariant::ClassicDxbc) {
        convert = TranslateClassicModule;
    }
#endif
    out_modules.clear();
    for (const u32 id : PerformanceShaderIds()) {
        const auto hit = resources.find(id + offset);
        if (hit == resources.end()) {
            return LosslessStatus::MissingShaders;
        }
        auto adopted = convert(hit->second);
        if (adopted.empty()) {
            return LosslessStatus::TranslationFailed;
        }
        out_modules.emplace(id, std::move(adopted));
    }
    return LosslessStatus::Ok;
}

[[nodiscard]] bool WriteShaderCache(const std::filesystem::path& path, const CacheHeader& header,
                                    const ShaderModules& modules) {
    Common::FS::IOFile file{path, Common::FS::FileAccessMode::Write,
                            Common::FS::FileType::BinaryFile};
    if (!file.IsOpen() || file.Write(header) != 1) {
        return false;
    }

    for (const auto& [id, words] : modules) {
        const u32 word_count = static_cast<u32>(words.size());
        if (file.Write(id) != 1 || file.Write(word_count) != 1 ||
            file.Write(words) != words.size()) {
            return false;
        }
    }
    return file.Flush();
}

[[nodiscard]] bool ReadShaderCache(const std::filesystem::path& path, u64 source_size,
                                   u64 source_hash, ShaderVariant variant,
                                   ShaderModules& out_modules) {
    if (!Common::FS::Exists(path)) {
        return false;
    }

    Common::FS::IOFile file{path, Common::FS::FileAccessMode::Read,
                            Common::FS::FileType::BinaryFile};
    CacheHeader header{};
    if (!file.IsOpen() || file.Read(header) != 1) {
        return false;
    }
    if (header.magic != CACHE_MAGIC || header.version != CACHE_VERSION ||
        header.source_size != source_size || header.source_hash != source_hash ||
        header.variant != static_cast<u32>(variant)) {
        return false;
    }

    out_modules.clear();
    for (u32 i = 0; i < header.module_count; ++i) {
        u32 id{};
        u32 word_count{};
        if (file.Read(id) != 1 || file.Read(word_count) != 1 || word_count == 0) {
            return false;
        }

        std::vector<u32> words(word_count);
        if (file.Read(words) != words.size()) {
            return false;
        }
        out_modules.emplace(id, std::move(words));
    }

    return HasPerformanceShaders(out_modules);
}

[[nodiscard]] LosslessStatus ReadImageFile(const std::filesystem::path& path,
                                          std::vector<u8>& out_image,
                                          u64 limit = std::numeric_limits<size_t>::max()) {
    if (!Common::FS::Exists(path)) {
        return LosslessStatus::NotInstalled;
    }
    if (!Common::FS::IsFile(path)) {
        return LosslessStatus::UnreadableFile;
    }

    Common::FS::IOFile file{path, Common::FS::FileAccessMode::Read,
                            Common::FS::FileType::BinaryFile};
    if (!file.IsOpen()) {
        return LosslessStatus::UnreadableFile;
    }

    const u64 length = file.GetSize();
    if (length > limit) {
        return LosslessStatus::FileTooLarge;
    }
    out_image.resize(static_cast<size_t>(length));
    if (out_image.empty() || file.Read(out_image) != out_image.size()) {
        return LosslessStatus::UnreadableFile;
    }
    return LosslessStatus::Ok;
}

[[nodiscard]] LosslessStatus ParseShaderSpans(std::span<const u8> image,
                                              ResourceSpans& out_resources,
                                              ShaderVariant* requested = nullptr) {
    const ImageReader reader{image};
    const std::optional<size_t> pe_offset = FindPeHeader(reader);
    if (!pe_offset) {
        return LosslessStatus::NotPortableExecutable;
    }

    const std::optional<size_t> data_directory =
        FindDataDirectory(reader, *pe_offset + 4 + COFF_HEADER_SIZE);
    if (!data_directory) {
        return LosslessStatus::NotPortableExecutable;
    }

    std::vector<Section> sections;
    if (!ReadSections(reader, *pe_offset, sections)) {
        return LosslessStatus::NotPortableExecutable;
    }

    u32 resource_rva{};
    if (!reader.Read(*data_directory + RESOURCE_DATA_DIRECTORY_INDEX * DATA_DIRECTORY_ENTRY_SIZE,
                     resource_rva) ||
        resource_rva == 0) {
        return LosslessStatus::MissingShaders;
    }

    const std::optional<size_t> resource_base = RvaToFileOffset(sections, resource_rva);
    if (!resource_base) {
        return LosslessStatus::NotPortableExecutable;
    }

    out_resources.clear();
    if (!CollectRcData(reader, sections, *resource_base, out_resources)) {
        return LosslessStatus::MissingShaders;
    }

    const auto variant = requested ? *requested : ShaderVariant::NativeFp16;
    if (variant != ShaderVariant::ClassicDxbc && HasNativeShaders(out_resources, variant)) {
        return LosslessStatus::Ok;
    }
#ifdef HAS_LSFG4
    // A device with optional FP16 support can also use an FP32-only native model.
    if (variant == ShaderVariant::NativeFp16 &&
        HasNativeShaders(out_resources, ShaderVariant::NativeFp32)) {
        if (requested) {
            *requested = ShaderVariant::NativeFp32;
        }
        return LosslessStatus::Ok;
    }
    if (HasClassicDxbc(out_resources)) {
        if (requested) {
            *requested = ShaderVariant::ClassicDxbc;
        }
        return LosslessStatus::Ok;
    }
#endif
    return LosslessStatus::MissingShaders;
}

} // Anonymous namespace

std::filesystem::path GetLosslessDllPath() {
    return Common::FS::GetEdenPath(Common::FS::EdenPath::LosslessDir) / LOSSLESS_DLL_FILE;
}

#ifdef HAS_LSFG4
LosslessStatus ReadLosslessModels(const std::filesystem::path& path, std::vector<u8>& image,
                                  LosslessModels& models) {
    models = {};
    // Classic DLLs do not have the 4.0 size restriction. Bound each of the two buffers
    // the importer may hold while comparing a Steam candidate with the installed file.
    constexpr u64 max_import_bytes = 128 * 1024 * 1024;
    const auto result = ReadImageFile(path, image, max_import_bytes);
    if (result != LosslessStatus::Ok) {
        return result;
    }
    ResourceSpans spans;
    auto variant = ShaderVariant::NativeFp16;
    models.classic = ParseShaderSpans(image, spans, &variant) == LosslessStatus::Ok;
    models.native_fp16 = models.classic && variant == ShaderVariant::NativeFp16;
    // A GPU without FP16 requests native FP32 and can fall back to verified DXBC.
    if (models.classic && !HasNativeShaders(spans, ShaderVariant::NativeFp32)) {
        models.needs_translation_without_fp16 =
            variant == ShaderVariant::ClassicDxbc || HasClassicDxbc(spans);
        models.fp16_only = models.native_fp16 && !models.needs_translation_without_fp16;
    }
    models.lsfg4 = image.size() <= ff4::maxFileBytes && ff4::accepts(image);
    if (!models.classic && image.size() > ff4::maxFileBytes) {
        return LosslessStatus::FileTooLarge;
    }
    return models.classic || models.lsfg4 ? LosslessStatus::Ok : LosslessStatus::MissingShaders;
}

LosslessStatus ReadLsfg4Model(const std::filesystem::path& path, std::vector<u8>& image) {
    const auto result = ReadImageFile(path, image, ff4::maxFileBytes);
    if (result != LosslessStatus::Ok) {
        return result;
    }
    return ff4::accepts(image) ? LosslessStatus::Ok : LosslessStatus::MissingShaders;
}
#endif

std::filesystem::path GetShaderCachePath() {
    return Common::FS::GetEdenPath(Common::FS::EdenPath::LosslessDir) / LOSSLESS_CACHE_FILE;
}

LosslessStatus ReadShaderResources(const std::filesystem::path& path,
                                   ShaderResources& out_resources) {
    std::vector<u8> image;
    const LosslessStatus read_status = ReadImageFile(path, image);
    if (read_status != LosslessStatus::Ok) {
        return read_status;
    }

    ResourceSpans spans;
    const LosslessStatus parse_status = ParseShaderSpans(image, spans);
    if (parse_status != LosslessStatus::Ok) {
        return parse_status;
    }

    out_resources.clear();
    for (const auto& [id, data] : spans) {
        out_resources.emplace(id, std::vector<u8>{data.begin(), data.end()});
    }
    return LosslessStatus::Ok;
}

LosslessStatus ValidateLosslessDll(const std::filesystem::path& path) {
    std::vector<u8> image;
    const LosslessStatus read_status = ReadImageFile(path, image);
    if (read_status != LosslessStatus::Ok) {
        return read_status;
    }

    ResourceSpans spans;
    return ParseShaderSpans(image, spans);
}

LosslessStatus GetInstalledLosslessStatus() {
    return ValidateLosslessDll(GetLosslessDllPath());
}

LosslessStatus LoadShaderModules(ShaderVariant& variant, ShaderModules& out_modules) {
    std::vector<u8> image;
    const LosslessStatus read_status = ReadImageFile(GetLosslessDllPath(), image);
    if (read_status != LosslessStatus::Ok) {
        return read_status;
    }

    const u64 source_size = image.size();
    const u64 source_hash =
        Common::CityHash64(reinterpret_cast<const char*>(image.data()), image.size());
    const std::filesystem::path cache_path = GetShaderCachePath();

    ResourceSpans spans;
    const LosslessStatus parse_status = ParseShaderSpans(image, spans, &variant);
    if (parse_status != LosslessStatus::Ok) {
        return parse_status;
    }

    if (ReadShaderCache(cache_path, source_size, source_hash, variant, out_modules)) {
        return LosslessStatus::Ok;
    }

    const LosslessStatus translate_status = TranslateAll(spans, variant, out_modules);
    if (translate_status != LosslessStatus::Ok) {
        return translate_status;
    }

    const CacheHeader header{
        .magic = CACHE_MAGIC,
        .version = CACHE_VERSION,
        .source_size = source_size,
        .source_hash = source_hash,
        .module_count = static_cast<u32>(out_modules.size()),
        .variant = static_cast<u32>(variant),
    };
    if (!WriteShaderCache(cache_path, header, out_modules)) {
        void(Common::FS::RemoveFile(cache_path));
        return LosslessStatus::CacheUnusable;
    }

    return LosslessStatus::Ok;
}

LosslessStatus BuildShaderCache() {
    ShaderModules modules;
    auto variant = ShaderVariant::NativeFp16;
    return LoadShaderModules(variant, modules);
}

bool RemoveInstalledLosslessDll() {
    const std::filesystem::path cache_path = GetShaderCachePath();
    if (Common::FS::Exists(cache_path)) {
        void(Common::FS::RemoveFile(cache_path));
    }

    const std::filesystem::path path = GetLosslessDllPath();
    if (!Common::FS::Exists(path)) {
        return true;
    }
    return Common::FS::RemoveFile(path);
}

} // namespace VideoCore::FrameGen
