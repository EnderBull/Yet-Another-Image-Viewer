// SPDX-License-Identifier: GPL-3.0-or-later
// Phase 6 (decisions Q17-Q21): list item facts, format badges, the gallery card
// model (RAW+JPG pairs, format groups), the native folder picker and the
// variable-capsule batch rename session. Platform neutral except the folder
// picker and the rename primitive (#ifdef _WIN32). The folder picker creates
// and releases its COM objects inside one ThreadComScope: no COM object is
// ever kept in a static.
#include "yaiv_native.h"

#include <algorithm>
#include <chrono>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <limits>
#include <mutex>
#include <new>
#include <string>
#include <system_error>
#include <vector>

#include "abi_types.h"
#include "yaiv/core/batch_rename.h"
#include "yaiv/core/extension_filter.h"
#include "yaiv/core/gallery_model.h"
#include "yaiv/core/image_metadata.h"
#include "yaiv/core/utf8.h"

#if defined(_WIN32)
#  include <windows.h>
#  include <shobjidl.h>
#  include "wic/com_init.h"
#endif

static_assert(sizeof(yaiv_gallery_entry) == 40, "yaiv_gallery_entry layout is mirrored in C#");
static_assert(offsetof(yaiv_gallery_entry, total_size) == 24, "yaiv_gallery_entry layout is mirrored in C#");
static_assert(sizeof(yaiv_gallery_group) == 16, "yaiv_gallery_group layout is mirrored in C#");
static_assert(sizeof(void*) != 8 || sizeof(yaiv_rename_item) == 40, "yaiv_rename_item layout is mirrored in C#");
static_assert(sizeof(void*) != 8 || offsetof(yaiv_rename_item, modified_local_seconds) == 24,
              "yaiv_rename_item layout is mirrored in C#");
static_assert(static_cast<int>(YAIV_RENAME_INVALID_NAME) == static_cast<int>(yaiv::core::RenameStatus::InvalidName),
              "YAIV_RENAME_* mirrors core::RenameStatus");
static_assert(static_cast<int>(YAIV_RENAME_EXISTS_ON_DISK) == static_cast<int>(yaiv::core::RenameStatus::ExistsOnDisk),
              "YAIV_RENAME_* mirrors core::RenameStatus");

struct yaiv_gallery {
    yaiv::core::GalleryModel model;
};

struct yaiv_batch_rename {
    std::mutex mutex;
    std::vector<yaiv::core::RenameItem> items;
    std::vector<std::string> folders;  // folders holding the items (as spelled by the items)
    std::vector<std::string> existing;  // every entry of those folders
    std::vector<yaiv::core::RenameToken> tokens;
    bool planned = false;
    yaiv::core::RenamePlan plan;
    std::vector<yaiv::core::RenameRecovery> unrecovered;
};

namespace {

namespace core = yaiv::core;
namespace fs = std::filesystem;
using yaiv::native::abi::CopyString;

int32_t ToIndex(std::size_t i) noexcept {
    return i == core::GalleryEntry::npos || i > static_cast<std::size_t>(std::numeric_limits<int32_t>::max())
               ? -1
               : static_cast<int32_t>(i);
}

std::vector<std::string> SplitKeys(const char* text) {
    std::vector<std::string> keys;
    if (text == nullptr) {
        return keys;
    }
    std::string_view s(text);
    while (!s.empty()) {
        const std::size_t semi = s.find(';');
        const std::string_view key = s.substr(0, semi);
        if (!key.empty()) {
            keys.emplace_back(key);
        }
        if (semi == std::string_view::npos) {
            break;
        }
        s.remove_prefix(semi + 1);
    }
    return keys;
}

std::string DirectoryOf(std::string_view path) {
    return std::string(path.substr(0, path.size() - core::FileNamePart(path).size()));
}

std::vector<std::string> ListFolders(const std::vector<std::string>& folders) {
    std::vector<std::string> existing;
    for (const std::string& folder : folders) {
        std::error_code ec;
        fs::directory_iterator it(core::PathFromUtf8(folder.empty() ? std::string(".") : folder),
                                  fs::directory_options::skip_permission_denied, ec);
        if (ec) {
            continue;
        }
        for (const fs::directory_iterator end; it != end; it.increment(ec)) {
            if (ec) {
                break;
            }
            existing.push_back(folder + core::PathToUtf8(it->path().filename()));
        }
    }
    return existing;
}

bool MoveNoReplace(const std::string& from, const std::string& to) {
#if defined(_WIN32)
    try {
        const std::wstring a = core::PathFromUtf8(from).wstring();
        const std::wstring b = core::PathFromUtf8(to).wstring();
        // No MOVEFILE_REPLACE_EXISTING: fails when `to` exists. Same folder:
        // a rename, never a copy.
        return ::MoveFileExW(a.c_str(), b.c_str(), MOVEFILE_WRITE_THROUGH) != 0;
    } catch (...) {
        return false;
    }
#else
    return core::PortableMoveNoReplace(from, to);
#endif
}

std::uint64_t RunTag(const void* salt) {
    std::uint64_t x = static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count()) ^
                      static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(salt));
    x ^= x >> 31;
    x *= 0x9e3779b97f4a7c15ull;
    return x ^ (x >> 29);
}

#if defined(_WIN32)
template <typename T>
class ComRef {
public:
    ComRef() = default;
    ~ComRef() {
        if (p_ != nullptr) {
            p_->Release();
        }
    }
    ComRef(const ComRef&) = delete;
    ComRef& operator=(const ComRef&) = delete;
    T* Get() const noexcept { return p_; }
    T** Put() noexcept { return &p_; }
    T* operator->() const noexcept { return p_; }

private:
    T* p_ = nullptr;
};

std::wstring Wide(std::string_view utf8) {
    return core::PathFromUtf8(utf8).wstring();
}
#endif

#if defined(_WIN32)
void SetPickerFolder(IFileDialog& dialog, const char* utf8InitialDir) {
    if (utf8InitialDir != nullptr && *utf8InitialDir != '\0') {
        std::error_code ec;
        const fs::path initial = core::PathFromUtf8(utf8InitialDir);
        if (fs::is_directory(initial, ec)) {
            ComRef<IShellItem> folder;
            if (SUCCEEDED(::SHCreateItemFromParsingName(initial.wstring().c_str(), nullptr, IID_IShellItem,
                                                        reinterpret_cast<void**>(folder.Put())))) {
                // SetFolder (not SetDefaultFolder): always open exactly the last choice.
                dialog.SetFolder(folder.Get());
            }
        }
    }
}

yaiv_status ShowPicker(IFileDialog& dialog, void* ownerHwnd, char* buffer, int32_t bufferSize, int32_t* requiredSize) {
    const HRESULT shown = dialog.Show(static_cast<HWND>(ownerHwnd));
    if (shown == HRESULT_FROM_WIN32(ERROR_CANCELLED)) {
        return YAIV_E_CANCELLED;
    }
    if (FAILED(shown)) {
        return YAIV_E_FAILED;
    }
    ComRef<IShellItem> result;
    if (FAILED(dialog.GetResult(result.Put()))) {
        return YAIV_E_FAILED;
    }
    PWSTR wide = nullptr;
    if (FAILED(result->GetDisplayName(SIGDN_FILESYSPATH, &wide)) || wide == nullptr) {
        return YAIV_E_FAILED;
    }
    std::string utf8;
    try {
        utf8 = core::PathToUtf8(fs::path(wide));
    } catch (...) {
        ::CoTaskMemFree(wide);
        throw;
    }
    ::CoTaskMemFree(wide);
    return CopyString(utf8, buffer, bufferSize, requiredSize);
}
#endif

}  // namespace

extern "C" {

// ---- list item facts / badges ------------------------------------------------------

yaiv_status YAIV_CALL yaiv_list_get_item_meta(const yaiv_list* list, int32_t index, uint64_t* outSize,
                                              int64_t* outMtimeUtcNs) {
    if (outSize != nullptr) *outSize = 0;
    if (outMtimeUtcNs != nullptr) *outMtimeUtcNs = 0;
    if (list == nullptr || index < 0) {
        return YAIV_E_INVALID_ARG;
    }
    std::lock_guard lock(list->mutex);
    const auto& infos = list->list.Infos();
    if (static_cast<std::size_t>(index) >= list->list.Size() || static_cast<std::size_t>(index) >= infos.size()) {
        return YAIV_E_INVALID_ARG;
    }
    const core::ImageFileInfo& info = infos[static_cast<std::size_t>(index)];
    if (outSize != nullptr) *outSize = info.size;
    if (outMtimeUtcNs != nullptr) *outMtimeUtcNs = info.modifiedTime;
    return YAIV_OK;
}

yaiv_status YAIV_CALL yaiv_format_badge(const char* utf8Path, char* buffer, int32_t bufferSize,
                                        int32_t* requiredSize) {
    if (utf8Path == nullptr) {
        return YAIV_E_INVALID_ARG;
    }
    try {
        return CopyString(core::FormatBadgeFromPath(utf8Path), buffer, bufferSize, requiredSize);
    } catch (...) {
        return YAIV_E_FAILED;
    }
}

// ---- gallery model --------------------------------------------------------------

yaiv_status YAIV_CALL yaiv_gallery_build(const yaiv_list* list, uint32_t flags, const char* utf8CollapsedKeys,
                                         yaiv_gallery** outGallery) {
    if (outGallery == nullptr) {
        return YAIV_E_INVALID_ARG;
    }
    *outGallery = nullptr;
    if (list == nullptr) {
        return YAIV_E_INVALID_ARG;
    }
    try {
        std::vector<core::GalleryItem> items;
        core::GalleryOptions options;
        {
            std::lock_guard lock(list->mutex);
            const auto& paths = list->list.Paths();
            const auto& infos = list->list.Infos();
            items.reserve(paths.size());
            for (std::size_t i = 0; i < paths.size(); ++i) {
                items.push_back(core::GalleryItem{paths[i], i < infos.size() ? infos[i] : core::ImageFileInfo{}});
            }
            options.sort = list->list.GetSortOrder();
        }
        options.combineRawJpg = (flags & YAIV_GALLERY_COMBINE_RAW_JPG) != 0;
        options.groupByFormat = (flags & YAIV_GALLERY_GROUP_BY_FORMAT) != 0;
        options.collapsedFormats = SplitKeys(utf8CollapsedKeys);
        auto gallery = std::make_unique<yaiv_gallery>();
        gallery->model = core::BuildGalleryEntries(items, options);
        *outGallery = gallery.release();
        return YAIV_OK;
    } catch (const std::bad_alloc&) {
        return YAIV_E_OUT_OF_MEMORY;
    } catch (...) {
        return YAIV_E_FAILED;
    }
}

void YAIV_CALL yaiv_gallery_destroy(yaiv_gallery* gallery) {
    delete gallery;
}

int32_t YAIV_CALL yaiv_gallery_entry_count(const yaiv_gallery* gallery) {
    return gallery == nullptr ? 0 : ToIndex(gallery->model.entries.size());
}

int32_t YAIV_CALL yaiv_gallery_group_count(const yaiv_gallery* gallery) {
    return gallery == nullptr ? 0 : ToIndex(gallery->model.groups.size());
}

yaiv_status YAIV_CALL yaiv_gallery_get_entries(const yaiv_gallery* gallery, int32_t first, yaiv_gallery_entry* items,
                                               int32_t count, uint32_t entryStructSize) {
    if (gallery == nullptr || first < 0 || count < 0 || (count > 0 && items == nullptr) ||
        entryStructSize < sizeof(yaiv_gallery_entry)) {
        return YAIV_E_INVALID_ARG;
    }
    const auto& entries = gallery->model.entries;
    if (static_cast<std::size_t>(first) + static_cast<std::size_t>(count) > entries.size()) {
        return YAIV_E_INVALID_ARG;
    }
    for (int32_t k = 0; k < count; ++k) {
        const core::GalleryEntry& e = entries[static_cast<std::size_t>(first + k)];
        auto* out = reinterpret_cast<yaiv_gallery_entry*>(reinterpret_cast<unsigned char*>(items) +
                                                          static_cast<std::size_t>(k) * entryStructSize);
        yaiv_gallery_entry v{};
        v.struct_size = sizeof(yaiv_gallery_entry);
        v.primary_index = ToIndex(e.primaryIndex);
        v.companion_index = ToIndex(e.companionIndex);
        v.thumbnail_index = e.IsPair() ? v.companion_index : v.primary_index;
        v.group_index = ToIndex(e.groupIndex);
        v.total_size = e.totalSize;
        v.mtime_utc_ns = e.info.modifiedTime;
        *out = v;
    }
    return YAIV_OK;
}

yaiv_status YAIV_CALL yaiv_gallery_get_group(const yaiv_gallery* gallery, int32_t index,
                                             yaiv_gallery_group* outGroup) {
    if (gallery == nullptr || outGroup == nullptr || index < 0 ||
        static_cast<std::size_t>(index) >= gallery->model.groups.size()) {
        return YAIV_E_INVALID_ARG;
    }
    const core::GalleryGroup& g = gallery->model.groups[static_cast<std::size_t>(index)];
    yaiv_gallery_group v{};
    v.struct_size = sizeof(yaiv_gallery_group);
    v.first_entry = ToIndex(g.first);
    v.entry_count = ToIndex(g.totalCount);
    v.collapsed = g.collapsed ? 1 : 0;
    *outGroup = v;
    return YAIV_OK;
}

yaiv_status YAIV_CALL yaiv_gallery_get_badge(const yaiv_gallery* gallery, int32_t entryIndex, char* buffer,
                                             int32_t bufferSize, int32_t* requiredSize) {
    if (gallery == nullptr || entryIndex < 0 || static_cast<std::size_t>(entryIndex) >= gallery->model.entries.size()) {
        return YAIV_E_INVALID_ARG;
    }
    try {
        return CopyString(gallery->model.entries[static_cast<std::size_t>(entryIndex)].badge, buffer, bufferSize,
                          requiredSize);
    } catch (...) {
        return YAIV_E_FAILED;
    }
}

yaiv_status YAIV_CALL yaiv_gallery_get_group_key(const yaiv_gallery* gallery, int32_t groupIndex, char* buffer,
                                                 int32_t bufferSize, int32_t* requiredSize) {
    if (gallery == nullptr || groupIndex < 0 || static_cast<std::size_t>(groupIndex) >= gallery->model.groups.size()) {
        return YAIV_E_INVALID_ARG;
    }
    try {
        return CopyString(gallery->model.groups[static_cast<std::size_t>(groupIndex)].key, buffer, bufferSize,
                          requiredSize);
    } catch (...) {
        return YAIV_E_FAILED;
    }
}

// ---- folder picker ----------------------------------------------------------------

yaiv_status YAIV_CALL yaiv_pick_folder(void* ownerHwnd, const char* utf8Title, const char* utf8InitialDir,
                                       char* buffer, int32_t bufferSize, int32_t* requiredSize) {
    if (requiredSize != nullptr) {
        *requiredSize = 0;
    }
    if (buffer == nullptr || bufferSize <= 0) {
        return YAIV_E_INVALID_ARG;
    }
    buffer[0] = '\0';
#if defined(_WIN32)
    try {
        yaiv::native::wic::ThreadComScope com;  // the UI thread is already an STA: then a no-op
        if (!com.Usable()) {
            return YAIV_E_FAILED;
        }
        ComRef<IFileOpenDialog> dialog;
        if (FAILED(::CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_IFileOpenDialog,
                                      reinterpret_cast<void**>(dialog.Put())))) {
            return YAIV_E_FAILED;
        }
        FILEOPENDIALOGOPTIONS options = 0;
        dialog->GetOptions(&options);
        dialog->SetOptions(options | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
        if (utf8Title != nullptr && *utf8Title != '\0') {
            const std::wstring title = Wide(utf8Title);
            dialog->SetTitle(title.c_str());
        }
        SetPickerFolder(*dialog.Get(), utf8InitialDir);
        return ShowPicker(*dialog.Get(), ownerHwnd, buffer, bufferSize, requiredSize);
    } catch (const std::bad_alloc&) {
        return YAIV_E_OUT_OF_MEMORY;
    } catch (...) {
        return YAIV_E_FAILED;
    }
#else
    (void)ownerHwnd;
    (void)utf8Title;
    (void)utf8InitialDir;
    return YAIV_E_UNSUPPORTED;
#endif
}

yaiv_status YAIV_CALL yaiv_pick_save_path(void* ownerHwnd, const char* utf8InitialDir,
    const char* utf8Stem, const char* utf8Extension, const char* utf8Filter, char* buffer,
    int32_t bufferSize, int32_t* requiredSize) {
    if (requiredSize != nullptr) {
        *requiredSize = 0;
    }
    if (buffer == nullptr || bufferSize <= 0 || utf8Stem == nullptr || utf8Extension == nullptr ||
        *utf8Extension == '\0' || utf8Filter == nullptr) {
        return YAIV_E_INVALID_ARG;
    }
    buffer[0] = '\0';
#if defined(_WIN32)
    try {
        yaiv::native::wic::ThreadComScope com;
        if (!com.Usable()) {
            return YAIV_E_FAILED;
        }
        ComRef<IFileSaveDialog> dialog;
        if (FAILED(::CoCreateInstance(CLSID_FileSaveDialog, nullptr, CLSCTX_INPROC_SERVER, IID_IFileSaveDialog,
                                      reinterpret_cast<void**>(dialog.Put())))) {
            return YAIV_E_FAILED;
        }
        FILEOPENDIALOGOPTIONS options = 0;
        const std::wstring extension = Wide(utf8Extension);
        const std::wstring pattern = L"*." + extension;
        const std::wstring filter = Wide(utf8Filter);
        const COMDLG_FILTERSPEC types[] = {{filter.c_str(), pattern.c_str()}};
        if (FAILED(dialog->GetOptions(&options)) ||
            FAILED(dialog->SetOptions(options | FOS_OVERWRITEPROMPT | FOS_PATHMUSTEXIST |
                                      FOS_NOCHANGEDIR | FOS_FORCEFILESYSTEM | FOS_NOTESTFILECREATE)) ||
            FAILED(dialog->SetFileTypes(1, types)) ||
            FAILED(dialog->SetDefaultExtension(extension.c_str())) ||
            FAILED(dialog->SetFileName(Wide(utf8Stem).c_str()))) {
            return YAIV_E_FAILED;
        }
        SetPickerFolder(*dialog.Get(), utf8InitialDir);
        return ShowPicker(*dialog.Get(), ownerHwnd, buffer, bufferSize, requiredSize);
    } catch (const std::bad_alloc&) {
        return YAIV_E_OUT_OF_MEMORY;
    } catch (...) {
        return YAIV_E_FAILED;
    }
#else
    (void)ownerHwnd;
    (void)utf8InitialDir;
    return YAIV_E_UNSUPPORTED;
#endif
}

// ---- batch rename ---------------------------------------------------------------

yaiv_status YAIV_CALL yaiv_batch_rename_create(const yaiv_rename_item* items, int32_t count, uint32_t flags,
                                               int32_t* cancelFlag, yaiv_batch_rename** outSession) {
    if (outSession == nullptr) {
        return YAIV_E_INVALID_ARG;
    }
    *outSession = nullptr;
    if (count < 0 || (count > 0 && items == nullptr)) {
        return YAIV_E_INVALID_ARG;
    }
    try {
        const core::CancellationToken cancel(cancelFlag);
        auto session = std::make_unique<yaiv_batch_rename>();
        session->items.reserve(static_cast<std::size_t>(count));
        for (int32_t i = 0; i < count; ++i) {
            const yaiv_rename_item& in = items[i];
            if (in.struct_size < sizeof(yaiv_rename_item) || in.utf8_path == nullptr || *in.utf8_path == '\0') {
                return YAIV_E_INVALID_ARG;
            }
            if (cancel.IsCancelled()) {
                return YAIV_E_CANCELLED;
            }
            core::RenameItem item;
            item.path = in.utf8_path;
            if (in.utf8_companion_path != nullptr) {
                item.companionPath = in.utf8_companion_path;
            }
            if (in.modified_local_seconds != INT64_MIN) {
                item.modifiedTime = core::CivilFromSeconds(in.modified_local_seconds);
            }
            item.width = in.width;
            item.height = in.height;
            if ((flags & YAIV_RENAME_READ_METADATA) != 0) {
                for (const std::string* source : {&item.path, &item.companionPath}) {
                    if (source->empty() || (item.captureTime && !item.camera.empty())) {
                        continue;
                    }
                    const core::ImageMetadata md = core::ReadImageMetadataFile(*source);
                    if (!item.captureTime) {
                        item.captureTime = core::ParseExifDateTime(md.exif.dateTimeOriginal);
                    }
                    if (item.camera.empty()) {
                        item.camera = md.exif.model;
                    }
                }
            }
            for (const std::string* p : {&item.path, &item.companionPath}) {
                if (p->empty()) {
                    continue;
                }
                std::string folder = DirectoryOf(*p);
                if (std::find(session->folders.begin(), session->folders.end(), folder) == session->folders.end()) {
                    session->folders.push_back(std::move(folder));
                }
            }
            session->items.push_back(std::move(item));
        }
        session->existing = ListFolders(session->folders);
        *outSession = session.release();
        return YAIV_OK;
    } catch (const std::bad_alloc&) {
        return YAIV_E_OUT_OF_MEMORY;
    } catch (...) {
        return YAIV_E_FAILED;
    }
}

void YAIV_CALL yaiv_batch_rename_destroy(yaiv_batch_rename* session) {
    delete session;
}

yaiv_status YAIV_CALL yaiv_batch_rename_plan(yaiv_batch_rename* session, const char* utf8Template,
                                             int32_t* outOkCount, int32_t* outConflictCount,
                                             int32_t* outErrorOffset) {
    if (outOkCount != nullptr) *outOkCount = 0;
    if (outConflictCount != nullptr) *outConflictCount = 0;
    if (outErrorOffset != nullptr) *outErrorOffset = -1;
    if (session == nullptr || utf8Template == nullptr) {
        return YAIV_E_INVALID_ARG;
    }
    try {
        core::RenameTemplateParse parsed = core::ParseRenameTemplate(utf8Template);
        std::lock_guard lock(session->mutex);
        if (!parsed.ok) {
            if (outErrorOffset != nullptr) {
                *outErrorOffset = ToIndex(parsed.errorOffset);
            }
            return YAIV_E_INVALID_ARG;
        }
        session->tokens = std::move(parsed.tokens);
        session->plan = core::PlanBatchRename(session->items, session->tokens, session->existing);
        session->planned = true;
        if (outOkCount != nullptr) *outOkCount = ToIndex(session->plan.okCount);
        if (outConflictCount != nullptr) *outConflictCount = ToIndex(session->plan.conflictCount);
        return YAIV_OK;
    } catch (const std::bad_alloc&) {
        return YAIV_E_OUT_OF_MEMORY;
    } catch (...) {
        return YAIV_E_FAILED;
    }
}

yaiv_status YAIV_CALL yaiv_batch_rename_get_status(const yaiv_batch_rename* session, int32_t index,
                                                   yaiv_rename_status* outStatus) {
    if (session == nullptr || outStatus == nullptr || index < 0) {
        return YAIV_E_INVALID_ARG;
    }
    auto* s = const_cast<yaiv_batch_rename*>(session);
    std::lock_guard lock(s->mutex);
    if (!s->planned || static_cast<std::size_t>(index) >= s->plan.records.size()) {
        return YAIV_E_INVALID_ARG;
    }
    *outStatus = static_cast<yaiv_rename_status>(s->plan.records[static_cast<std::size_t>(index)].status);
    return YAIV_OK;
}

yaiv_status YAIV_CALL yaiv_batch_rename_get_new_name(const yaiv_batch_rename* session, int32_t index,
                                                     int32_t companion, char* buffer, int32_t bufferSize,
                                                     int32_t* requiredSize) {
    if (session == nullptr || index < 0) {
        return YAIV_E_INVALID_ARG;
    }
    try {
        auto* s = const_cast<yaiv_batch_rename*>(session);
        std::lock_guard lock(s->mutex);
        if (!s->planned || static_cast<std::size_t>(index) >= s->plan.records.size()) {
            return YAIV_E_INVALID_ARG;
        }
        const core::RenameRecord& r = s->plan.records[static_cast<std::size_t>(index)];
        return CopyString(companion != 0 ? r.companionNewName : r.newName, buffer, bufferSize, requiredSize);
    } catch (...) {
        return YAIV_E_FAILED;
    }
}

yaiv_status YAIV_CALL yaiv_batch_rename_execute(yaiv_batch_rename* session, int32_t* outRenamedFiles) {
    if (outRenamedFiles != nullptr) {
        *outRenamedFiles = 0;
    }
    if (session == nullptr) {
        return YAIV_E_INVALID_ARG;
    }
    try {
        std::lock_guard lock(session->mutex);
        if (!session->planned) {
            return YAIV_E_INVALID_ARG;
        }
        session->unrecovered.clear();
        // The folder may have changed while the dialog was open: plan again
        // against a fresh listing, with fresh temporary names.
        session->existing = ListFolders(session->folders);
        session->plan = core::PlanBatchRename(session->items, session->tokens, session->existing, RunTag(session));
        if (session->plan.conflictCount != 0) {
            return YAIV_E_FILE_EXISTS;
        }
        if (session->plan.okCount == 0) {
            return YAIV_OK;  // nothing to rename
        }
        core::RenameExecution run = core::ExecuteRenamePlan(session->plan, MoveNoReplace);
        session->unrecovered = std::move(run.unrecovered);
        if (outRenamedFiles != nullptr) {
            *outRenamedFiles = ToIndex(run.completed);
        }
        if (run.ok) {
            return YAIV_OK;
        }
        return run.rolledBack ? YAIV_E_IO : YAIV_E_FAILED;
    } catch (const std::bad_alloc&) {
        return YAIV_E_OUT_OF_MEMORY;
    } catch (...) {
        return YAIV_E_FAILED;
    }
}

int32_t YAIV_CALL yaiv_batch_rename_last_unrecovered_count(yaiv_batch_rename* session) {
    if (session == nullptr) {
        return 0;
    }
    try {
        std::lock_guard lock(session->mutex);
        return ToIndex(session->unrecovered.size());
    } catch (...) {
        return 0;
    }
}

yaiv_status YAIV_CALL yaiv_batch_rename_last_unrecovered_path(yaiv_batch_rename* session, int32_t index,
    int32_t original, char* buffer, int32_t bufferSize, int32_t* requiredSize) {
    if (session == nullptr || index < 0) {
        return YAIV_E_INVALID_ARG;
    }
    try {
        std::lock_guard lock(session->mutex);
        if (static_cast<std::size_t>(index) >= session->unrecovered.size()) {
            return YAIV_E_INVALID_ARG;
        }
        const auto& entry = session->unrecovered[static_cast<std::size_t>(index)];
        return CopyString(original != 0 ? entry.originalPath : entry.currentPath, buffer, bufferSize, requiredSize);
    } catch (...) {
        return YAIV_E_FAILED;
    }
}

}  // extern "C"
