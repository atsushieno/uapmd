
#include <algorithm>
#include <fstream>
#include <format>
#include <optional>
#include <iostream>
#include <stdexcept>
#include <sstream>
#include <cstring>
#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif
// cpplocate is a desktop-only library: excluded on Android, Emscripten, and iOS.
// CMake sets UAPMD_ENABLE_CPPLOCATE=OFF for those platforms; guard the include here too.
#if !ANDROID && !defined(__EMSCRIPTEN__) && !(defined(__APPLE__) && TARGET_OS_IPHONE)
#include <cpplocate/cpplocate.h>
#include <choc/platform/choc_Execute.h>
#endif
#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#endif
#include <choc/text/choc_JSON.h>
#include "uapmd-plugin-hosting/uapmd-plugin-hosting.hpp"
#include "../ipc/ScanSessionManager.hpp"
#include "../ipc/InProcessScanSessionManager.hpp"
#include "../ipc/RemoteScanSessionManager.hpp"

namespace uapmd_plugin_hosting {

#ifdef __EMSCRIPTEN__
EM_JS(void, uapmd_sync_browser_fs_async, (const char* pathPtr, const char* kindPtr), {
    const path = UTF8ToString(pathPtr);
    const kind = UTF8ToString(kindPtr);
    if (typeof FS === 'undefined' || !FS.syncfs)
        return;
    FS.syncfs(false, function(err) {
        if (err)
            console.error('[uapmd] Failed to persist ' + kind + ' to browser filesystem:', path, err);
        else
            console.log('[uapmd] Persisted ' + kind + ' to browser filesystem:', path);
    });
});
#endif

static void syncBrowserFsAsync(const std::filesystem::path& path, const char* kind) {
#ifdef __EMSCRIPTEN__
    if (path.empty())
        return;
    auto pathString = path.string();
    if (remidy::EventLoop::runningOnMainThread())
        uapmd_sync_browser_fs_async(pathString.c_str(), kind);
    else
        remidy::EventLoop::runTaskOnMainThread([pathString = std::move(pathString), kindString = std::string(kind)]() {
            uapmd_sync_browser_fs_async(pathString.c_str(), kindString.c_str());
        });
#else
    (void) path;
    (void) kind;
#endif
}

class PluginScanToolImpl final : public PluginScanTool {
public:
    PluginScanToolImpl();

    AudioPluginCatalog& catalog() override { return catalog_; }
    const AudioPluginCatalog& catalog() const override { return catalog_; }

    std::vector<AudioPluginCatalogEntry*> filterByFormat(std::vector<AudioPluginCatalogEntry*> entries,
                                                    std::string format) override {
        erase_if(entries, [format](AudioPluginCatalogEntry* entry) { return entry->format() != format; });
        return entries;
    }

    std::vector<AudioPluginFormat*> formats() override { return formatManager_.formats(); }
    void addFormat(AudioPluginFormat* item) override { formatManager_.addFormat(item); }

    std::filesystem::path& pluginListCacheFile() override { return plugin_list_cache_file; }
    std::filesystem::path& searchPathSettingsFile() override { return search_path_settings_file_; }
    void loadSearchPathSettings() override;
    void saveSearchPathSettings() override;
    void performPluginScanning(bool requireFastScanning,
                               ScanMode mode,
                               bool forceRescan,
                               double bundleTimeoutSeconds,
                               PluginScanObserver* observer) override;
    void performPluginScanning(bool requireFastScanning,
                               std::filesystem::path& pluginListCacheFile,
                               ScanMode mode,
                               bool forceRescan,
                               double bundleTimeoutSeconds,
                               PluginScanObserver* observer) override;
    void savePluginListCache() override { savePluginListCache(plugin_list_cache_file); }
    void savePluginListCache(std::filesystem::path& fileToSave) override {
        if (fileToSave.empty())
            return;
        AudioPluginCatalog cacheCatalog;
        for (auto* entry : catalog_.getPlugins()) {
            if (shouldStoreInPluginListCache(*entry))
                cacheCatalog.add(*entry);
        }
        cacheCatalog.save(fileToSave);
        syncBrowserFsAsync(fileToSave, "plugin cache");
    }
    void flushBlocklist() override { saveBlocklistToDisk(); }

    std::vector<BlocklistEntry> blocklistEntries() const override;
    bool unblockBundle(const std::string& entryId) override;
    void clearBlocklist() override;
    void addToBlocklist(const std::string& formatName, const std::string& pluginId, const std::string& reason) override;
    std::string lastScanError() const override;
    bool safeToInstantiate(AudioPluginFormat* format, AudioPluginCatalogEntry* entry) override;
    bool shouldCreateInstanceOnUIThread(AudioPluginFormat* format, AudioPluginCatalogEntry* entry) override;
    bool isBundleBlocklisted(const std::string& formatName, const std::filesystem::path& bundlePath) const override;

protected:
    void mergeScanResults(std::vector<AudioPluginCatalogEntry> results) override;
    std::string makeBlocklistId(const std::string& formatName, const std::string& pluginId) const;
    bool isBlocklisted(const std::string& formatName, const std::string& pluginId) const;
    ScanSessionManager& ensureRemoteSessionManager();
    ScanSessionManager& ensureInProcessSessionManager();
    void loadBlocklistFromDisk();
    std::filesystem::path search_path_settings_file_{};
    void saveBlocklistToDisk() const;
    bool canPersistBlocklist() const;
    bool shouldStoreInPluginListCache(const AudioPluginCatalogEntry& entry) const;
    void setLastScanError(std::string message);
    void notifyBundleScanStarted(const std::filesystem::path& bundlePath,
                                 PluginScanObserver* observer) const override;
    void notifyBundleScanCompleted(const std::filesystem::path& bundlePath,
                                   PluginScanObserver* observer) const override;
    void notifySlowScanStarted(uint32_t totalBundles, PluginScanObserver* observer) const override;
    void notifySlowScanCompleted(PluginScanObserver* observer) const override;
    void notifyScanError(const std::string& message, PluginScanObserver* observer) override;
    bool isScanCancellationRequested(PluginScanObserver* observer) const override;

private:
    SlowScanCatalog prepareSlowScanCatalog(const std::vector<AudioPluginFormat*>& formats,
                                           bool requireFastScanning,
                                           std::filesystem::path& pluginListCacheFile,
                                           bool forceRescan,
                                           double bundleTimeoutSeconds,
                                           std::string& slowScanReportText);
    void executeSlowScanCatalog(const SlowScanCatalog& catalog,
                                const std::vector<AudioPluginFormat*>& formats,
                                bool requireFastScanning,
                                std::filesystem::path& pluginListCacheFile,
                                ScanMode mode,
                                bool forceRescan,
                                double bundleTimeoutSeconds,
                                PluginScanObserver* observer);

    std::filesystem::path plugin_list_cache_file{};
    PluginFormatManager formatManager_{};
    AudioPluginCatalog catalog_{};
    mutable std::mutex stateMutex_{};
    std::vector<BlocklistEntry> blocklistEntries_{};
    std::filesystem::path blocklist_file_{};
    std::unique_ptr<ScanSessionManager> inProcessSessionManager_{};
    std::unique_ptr<ScanSessionManager> remoteSessionManager_{};
    std::string lastScanErrorMessage_{};
};

std::optional<std::string> extractJsonPayload(const std::string& text) {
    auto locate = [](char openChar, char closeChar, size_t startIdx, const std::string& input) -> std::optional<std::string> {
        if (startIdx == std::string::npos)
            return std::nullopt;
        int depth = 0;
        bool inString = false;
        bool escape = false;
        for (size_t i = startIdx; i < input.size(); ++i) {
            char c = input[i];
            if (inString) {
                if (escape) {
                    escape = false;
                    continue;
                }
                if (c == '\\') {
                    escape = true;
                    continue;
                }
                if (c == '"')
                    inString = false;
                continue;
            }
            if (c == '"') {
                inString = true;
                continue;
            }
            if (c == openChar) {
                ++depth;
                continue;
            }
            if (c == closeChar) {
                --depth;
                if (depth == 0)
                    return input.substr(startIdx, i - startIdx + 1);
            }
        }
        return std::nullopt;
    };

    auto objectStart = text.find('{');
    auto arrayStart = text.find('[');
    bool useArray = false;
    size_t startIdx = std::string::npos;
    if (arrayStart != std::string::npos &&
        (objectStart == std::string::npos || arrayStart < objectStart)) {
        useArray = true;
        startIdx = arrayStart;
    } else {
        startIdx = objectStart;
    }

    if (useArray)
        return locate('[', ']', startIdx, text);
    return locate('{', '}', startIdx, text);
}

const char* TOOLING_DIR_NAME= "remidy-tooling";

// This file is already inside namespace uapmd_plugin_hosting at this point.
namespace {
    std::filesystem::path& applicationDataDirectoryStorage() {
        static std::filesystem::path instance{};
        return instance;
    }
}

void applicationDataDirectory(std::filesystem::path path) {
    applicationDataDirectoryStorage() = std::move(path);
}

const std::filesystem::path& applicationDataDirectory() {
    return applicationDataDirectoryStorage();
}

void persistApplicationData() {
    syncBrowserFsAsync(applicationDataDirectory(), "application data");
}

namespace {
    std::filesystem::path& applicationCacheDirectoryStorage() {
        static std::filesystem::path instance{};
        return instance;
    }
}

void applicationCacheDirectory(std::filesystem::path path) {
    applicationCacheDirectoryStorage() = std::move(path);
}

const std::filesystem::path& applicationCacheDirectory() {
    return applicationCacheDirectoryStorage();
}

PluginScanToolImpl::PluginScanToolImpl() {
#if ANDROID
    std::filesystem::path dir{};
#elif defined(__EMSCRIPTEN__)
    std::filesystem::path dir{"/browser/remidy-tooling"};
#elif (defined(__APPLE__) && TARGET_OS_IPHONE)
    // No filesystem-based plugin cache path on iOS (sandboxed app bundle).
    std::filesystem::path dir{};
#else
    // cpplocate answers with a string, and every other branch here deals in paths. Kept
    // a path so that `dir` has one type on every platform: as a string this assigns from
    // a path just below, which compiles only where path::value_type is char.
    std::filesystem::path dir{cpplocate::localDir(TOOLING_DIR_NAME)};
#endif
    // An application that knows better -- because only it can, on a sandboxed platform --
    // has the last word.
    if (auto& supplied = applicationDataDirectory(); !supplied.empty())
        dir = supplied;
    else if (!dir.empty())
        applicationDataDirectory(dir);

    plugin_list_cache_file = dir.empty() ? std::filesystem::path{} : dir / "plugin-list-cache.json";
    blocklist_file_ = dir.empty() ? std::filesystem::path{} : dir / "plugin-blocklist.json";
    search_path_settings_file_ = dir.empty() ? std::filesystem::path{} : dir / "plugin-search-paths.json";
    loadBlocklistFromDisk();

}

void PluginScanToolImpl::performPluginScanning(bool requireFastScanning,
                                               ScanMode mode,
                                               bool forceRescan,
                                               double bundleTimeoutSeconds,
                                               PluginScanObserver* observer) {
    performPluginScanning(requireFastScanning, plugin_list_cache_file, mode, forceRescan, bundleTimeoutSeconds, observer);
}

void PluginScanToolImpl::performPluginScanning(bool requireFastScanning,
                                               std::filesystem::path& pluginListCacheFile,
                                               ScanMode mode,
                                               bool forceRescan,
                                               double bundleTimeoutSeconds,
                                               PluginScanObserver* observer) {
    setLastScanError({});
    std::string planReport;
    const auto& formatList = formatManager_.formatView();
    auto catalogPlan = prepareSlowScanCatalog(formatList,
                                              requireFastScanning,
                                              pluginListCacheFile,
                                              forceRescan,
                                              bundleTimeoutSeconds,
                                              planReport);
    if (!planReport.empty())
        std::cout << planReport << std::endl;
    executeSlowScanCatalog(catalogPlan,
                           formatList,
                           requireFastScanning,
                           pluginListCacheFile,
                           mode,
                           forceRescan,
                           bundleTimeoutSeconds,
                           observer);
}

uapmd_plugin_hosting::SlowScanCatalog PluginScanToolImpl::prepareSlowScanCatalog(const std::vector<AudioPluginFormat*>& formats,
                                                                                       bool requireFastScanning,
                                                                                       std::filesystem::path& pluginListCacheFile,
                                                                                       bool forceRescan,
                                                                                       double bundleTimeoutSeconds,
                                                                                       std::string& slowScanReportText) {
    SlowScanCatalog catalogPlan;
    plugin_list_cache_file = pluginListCacheFile;
    slowScanReportText.clear();
    if (forceRescan)
        catalog_.clear();
    else if (!pluginListCacheFile.empty() && std::filesystem::exists(pluginListCacheFile)) {
        AudioPluginCatalog cachedCatalog;
        cachedCatalog.load(pluginListCacheFile);
        std::vector<AudioPluginCatalogEntry> cachedSlowEntries;
        for (auto* entry : cachedCatalog.getPlugins()) {
            if (shouldStoreInPluginListCache(*entry))
                cachedSlowEntries.emplace_back(*entry);
        }
        mergeScanResults(std::move(cachedSlowEntries));
    }

    size_t slowBundleTotal = 0;
    std::ostringstream planStream;
    planStream << "Slow scanning catalog\n";
    bool catalogModified = false;

    for (auto* format : formats) {
        if (!format)
            continue;
        auto scanning = format->scanning();
        if (!scanning)
            continue;
        auto fileScanning = dynamic_cast<AudioPluginFileOrUrlScanning*>(scanning);

        auto fastResults = scanning->getAllFastScannablePlugins();
        if (!fastResults.empty()) {
            mergeScanResults(std::move(fastResults));
            catalogModified = true;
        }

        if (requireFastScanning)
            continue;

        bool scanMayBeSlow = scanning->scanningMayBeSlow();
        if (!scanMayBeSlow)
            continue;

        if (!fileScanning) {
            notifyScanError(std::format("Format {} reports slow scanning but does not implement AudioPluginFileOrUrlScanning.", format->name()), nullptr);
            continue;
        }

        auto cachedEntries = filterByFormat(catalog_.getPlugins(), format->name());
        bool hasCachedSlowEntries = std::any_of(cachedEntries.begin(), cachedEntries.end(), [this](auto* entry) {
            return entry && shouldStoreInPluginListCache(*entry);
        });
        if (!forceRescan && hasCachedSlowEntries)
            continue;

        auto bundles = fileScanning->enumerateCandidateBundles(requireFastScanning);
        std::vector<std::filesystem::path> slowBundles;
        slowBundles.reserve(bundles.size());
        for (const auto& bundle : bundles) {
            if (isBundleBlocklisted(format->name(), bundle))
                continue;
            bool requiresLoad = scanning->scanRequiresLoadLibrary(bundle);
            if (requiresLoad)
                slowBundles.push_back(bundle);
        }

        if (!slowBundles.empty()) {
            planStream << "\n[" << format->name() << "]\n";
            for (const auto& bundle : slowBundles) {
                planStream << " - " << bundle << "\n";
            }
            slowBundleTotal += slowBundles.size();
            catalogPlan.push_back(SlowScanEntry{format, std::move(slowBundles)});
        }
    }

    if (slowBundleTotal == 0)
        planStream << "\nAll plugin bundles were handled locally.\n";
    if (catalogModified && !plugin_list_cache_file.empty()) {
        try {
            savePluginListCache(plugin_list_cache_file);
        } catch (...) {
            // ignore cache write errors here; slow scan will surface errors later if needed.
        }
    }
    slowScanReportText = planStream.str();
    return catalogPlan;
}

void PluginScanToolImpl::executeSlowScanCatalog(const SlowScanCatalog& catalogPlan,
                                                const std::vector<AudioPluginFormat*>& /*formats*/,
                                                bool requireFastScanning,
                                                std::filesystem::path& pluginListCacheFile,
                                                ScanMode mode,
                                                bool forceRescan,
                                                double bundleTimeoutSeconds,
                                                PluginScanObserver* observer) {
    uint32_t totalBundles = 0;
    for (const auto& entry : catalogPlan)
        totalBundles += static_cast<uint32_t>(entry.bundles.size());
    if (totalBundles > 0)
        notifySlowScanStarted(totalBundles, observer);

    if (!catalogPlan.empty()) {
#if ANDROID || defined(__EMSCRIPTEN__) || (defined(__APPLE__) && TARGET_OS_IPHONE)
        if (mode == ScanMode::Remote) {
            notifyScanError("Remote scanning is unavailable on this platform.", observer);
            notifySlowScanCompleted(observer);
            return;
        }
#endif
        if (mode == ScanMode::Remote && !pluginListCacheFile.empty())
            savePluginListCache(pluginListCacheFile);
        ScanSessionManager* manager = mode == ScanMode::Remote
                                      ? &ensureRemoteSessionManager()
                                      : &ensureInProcessSessionManager();
        manager->runScan(*this,
                         catalogPlan,
                         requireFastScanning,
                         pluginListCacheFile,
                         forceRescan,
                         bundleTimeoutSeconds,
                         observer);
    }

    notifySlowScanCompleted(observer);
}

void PluginScanToolImpl::mergeScanResults(std::vector<AudioPluginCatalogEntry> results) {
    for (auto& entry : results) {
        if (!catalog_.contains(entry.format(), entry.pluginId()))
            catalog_.add(std::move(entry));
    }
}


bool PluginScanToolImpl::safeToInstantiate(AudioPluginFormat* format, AudioPluginCatalogEntry *entry) {
    auto displayName = entry->displayName();
    auto vendor = entry->vendorName();
    bool skip = false;

    if (isBlocklisted(format->name(), entry->pluginId()))
        return false;

    // Not sure when it started, but their AU version stalls while instantiating.
    // Note that they can be instantiated just fine. Maybe just instancing them among many.
    if (format->name() == "AU" && vendor == "Tracktion")
        skip = true;

    // They somehow trigger scanner crashes.
    // Note that they can be instantiated just fine. Maybe just instancing them among many.
    if (format->name() == "CLAP" && displayName == "Floe")
        skip = true;
    if (format->name() == "CLAP" && displayName == "Zebrify")
        skip = true;
    if (format->name() == "CLAP" && displayName == "Zebralette3")
        skip = true;
    if (format->name() == "CLAP" && displayName == "ysfx-s instrument")
        skip = true;
    if (format->name() == "CLAP" && displayName == "ysfx-s FX")
        skip = true;
    if (format->name() == "CLAP" && displayName == "Ragnarok2")
        skip = true;

    if (format->name() == "AU" && displayName == "RX 9 Monitor")
        skip = true;

#if __APPLE__ || WIN32
    // they generate *.dylib in .ttl, but the library is *.so...
    if (format->name() == "LV2" && displayName == "AIDA-X")
        skip = true;
    // they generate *.so in .ttl, but the library is *.dylib...
    if (format->name() == "LV2" && displayName.starts_with("sfizz"))
        skip = true;
#endif

    return !skip;
}

bool PluginScanToolImpl::shouldCreateInstanceOnUIThread(AudioPluginFormat *format, AudioPluginCatalogEntry* entry) {
    auto displayName = entry->displayName();
    auto vendor = entry->vendorName();
    bool forceMainThread =
        // not sure why
        format->name() == "AU" && displayName == "FL Studio"
        || format->name() == "AU" && displayName == "SINE Player"
        || format->name() == "AU" && displayName == "AUSpeechSynthesis"
        // QObject::killTimer: Timers cannot be stopped from another thread
        // QObject::~QObject: Timers cannot be stopped from another thread
        || format->name() == "AU" && displayName.contains("Massive X")
        // [threadmgrsupport] _TSGetMainThread_block_invoke():Main thread potentially initialized incorrectly, cf <rdar://problem/67741850>
        || format->name() == "AU" && displayName == "Bite"
        // WARNING: QApplication was not created in the main() thread
        || format->name() == "AU" && displayName == "Raum"
        || format->name() == "AU" && displayName == "Guitar Rig 6 FX"
        || format->name() == "AU" && displayName == "Guitar Rig 6 MFX"
        || format->name() == "AU" && displayName == "Vienna Synchron Player"
        // EXC_BAD_ACCESS, maybe because they are JUCE
        || format->name() == "AU" && displayName == "DDSP Effect"
        || format->name() == "AU" && displayName == "DDSP Synth"
        || format->name() == "AU" && displayName == "Plugin Buddy"
        || format->name() == "AU" && displayName == "Synthesizer V Studio Plugin"
        // EXC_BAD_ACCESS, not sure why
        || format->name() == "AU" && displayName == "BBC Symphony Orchestra"
        || format->name() == "AU" && displayName == "LABS"
        || format->name() == "AU" && displayName == "BFD Player"
        || format->name() == "AU" && displayName == "RX 9 Music Rebalance"
        || format->name() == "AU" && displayName == "RX 9 Spectral Editor"
        || format->name() == "AU" && displayName == "Ozone 9"
        || format->name() == "AU" && displayName == "Absynth 5"
        || format->name() == "AU" && displayName == "Absynth 5 MFX"
        || format->name() == "AU" && displayName == "FM8"
        || format->name() == "AU" && displayName == "Massive X"
        || format->name() == "AU" && displayName == "Reaktor 6"
        || format->name() == "AU" && displayName == "Reaktor 6 MFX"
        || format->name() == "AU" && displayName == "Reaktor 6 MIDIFX"
        || format->name() == "AU" && displayName == "Kontakt 8"
        // Some JUCE plugins are NOT designed to work in thread safe manner (JUCE behaves like VST3).
        // (Use AddressSanitizer to detect such failing ones.)
        //
        // (It may not be everything from Tracktion, but there are too many #T* plugins.)
        || format->name() == "AU" && vendor == "Tracktion"
    ;
    return forceMainThread || format->requiresUIThreadOn(entry) != UIThreadNotRequired;
}

std::vector<uapmd_plugin_hosting::BlocklistEntry> PluginScanToolImpl::blocklistEntries() const {
    std::lock_guard<std::mutex> lock(stateMutex_);
    return blocklistEntries_;
}

std::string PluginScanToolImpl::lastScanError() const {
    std::lock_guard<std::mutex> lock(stateMutex_);
    return lastScanErrorMessage_;
}

bool PluginScanToolImpl::unblockBundle(const std::string& entryId) {
    bool removed = false;
    {
        std::lock_guard<std::mutex> lock(stateMutex_);
        auto it = std::remove_if(blocklistEntries_.begin(), blocklistEntries_.end(), [&](const BlocklistEntry& entry) {
            return entry.id == entryId;
        });
        if (it != blocklistEntries_.end()) {
            blocklistEntries_.erase(it, blocklistEntries_.end());
            removed = true;
        }
    }
    if (removed)
        saveBlocklistToDisk();
    return removed;
}

void PluginScanToolImpl::clearBlocklist() {
    bool changed = false;
    {
        std::lock_guard<std::mutex> lock(stateMutex_);
        if (!blocklistEntries_.empty()) {
            blocklistEntries_.clear();
            changed = true;
        }
    }
    if (changed)
        saveBlocklistToDisk();
}

void PluginScanToolImpl::addToBlocklist(const std::string& formatName, const std::string& pluginId, const std::string& reason) {
    bool changed = false;
    auto id = makeBlocklistId(formatName, pluginId);
    auto now = std::chrono::system_clock::now();
    {
        std::lock_guard<std::mutex> lock(stateMutex_);
        auto it = std::find_if(blocklistEntries_.begin(), blocklistEntries_.end(), [&](const BlocklistEntry& entry) {
            return entry.id == id;
        });
        if (it != blocklistEntries_.end()) {
            it->reason = reason;
            it->timestamp = now;
            changed = true;
        } else {
            blocklistEntries_.push_back(BlocklistEntry{ id, formatName, pluginId, reason, now });
            changed = true;
        }
    }
    if (changed)
        saveBlocklistToDisk();
}

std::string PluginScanToolImpl::makeBlocklistId(const std::string& formatName, const std::string& pluginId) const {
    return formatName + ":" + pluginId;
}

bool PluginScanToolImpl::isBlocklisted(const std::string& formatName, const std::string& pluginId) const {
    auto id = makeBlocklistId(formatName, pluginId);
    std::lock_guard<std::mutex> lock(stateMutex_);
    return std::any_of(blocklistEntries_.begin(), blocklistEntries_.end(), [&](const BlocklistEntry& entry) {
        return entry.id == id;
    });
}

bool PluginScanToolImpl::isBundleBlocklisted(const std::string& formatName,
                                                         const std::filesystem::path& bundlePath) const {
    return isBlocklisted(formatName, bundlePath.lexically_normal().string());
}

uapmd_plugin_hosting::ScanSessionManager& PluginScanToolImpl::ensureInProcessSessionManager() {
    if (!inProcessSessionManager_)
        inProcessSessionManager_ = std::make_unique<InProcessScanSessionManager>();
    return *inProcessSessionManager_;
}

uapmd_plugin_hosting::ScanSessionManager& PluginScanToolImpl::ensureRemoteSessionManager() {
#if ANDROID || defined(__EMSCRIPTEN__) || (defined(__APPLE__) && TARGET_OS_IPHONE)
    throw std::runtime_error("Remote scanning is unavailable on this platform.");
#else
    if (!remoteSessionManager_)
        remoteSessionManager_ = std::make_unique<RemoteScanSessionManager>();
    return *remoteSessionManager_;
#endif
}

void PluginScanToolImpl::loadBlocklistFromDisk() {
    if (!canPersistBlocklist())
        return;

    std::error_code ec;
    if (!std::filesystem::exists(blocklist_file_, ec))
        return;

    std::ostringstream ss;
    std::ifstream ifs{blocklist_file_};
    if (!ifs)
        return;
    ss << ifs.rdbuf();
    auto content = ss.str();
    if (content.empty())
        return;

    try {
        auto json = choc::json::parse(content);
        auto view = json.getView();
        if (!view.isArray())
            return;
        std::vector<BlocklistEntry> loaded;
        loaded.reserve(view.size());
        for (auto entry : view) {
            BlocklistEntry item{};
            auto id = entry["id"];
            auto format = entry["format"];
            auto plugin = entry["pluginId"];
            auto reason = entry["reason"];
            auto timestamp = entry["timestamp"];
            if (id.isVoid() || format.isVoid() || plugin.isVoid())
                continue;
            item.id = id.toString();
            item.format = format.toString();
            item.pluginId = plugin.toString();
            item.reason = reason.isVoid() ? std::string{} : reason.toString();
            if (!timestamp.isVoid() && timestamp.isInt64()) {
                auto millis = std::chrono::milliseconds(timestamp.getInt64());
                item.timestamp = std::chrono::system_clock::time_point{millis};
            } else {
                item.timestamp = std::chrono::system_clock::now();
            }
            loaded.emplace_back(std::move(item));
        }
        std::lock_guard<std::mutex> lock(stateMutex_);
        blocklistEntries_ = std::move(loaded);
    } catch (...) {
        // Ignore malformed blocklist files for now.
    }
}

void PluginScanToolImpl::saveBlocklistToDisk() const {
    if (!canPersistBlocklist())
        return;

    std::vector<BlocklistEntry> snapshot;
    {
        std::lock_guard<std::mutex> lock(stateMutex_);
        snapshot = blocklistEntries_;
    }

    std::vector<choc::value::Value> serialized;
    serialized.reserve(snapshot.size());
    for (const auto& entry : snapshot) {
        auto millis = std::chrono::duration_cast<std::chrono::milliseconds>(entry.timestamp.time_since_epoch()).count();
        serialized.emplace_back(choc::value::createObject("BlocklistEntry",
                                                          "id", entry.id,
                                                          "format", entry.format,
                                                          "pluginId", entry.pluginId,
                                                          "reason", entry.reason,
                                                          "timestamp", static_cast<int64_t>(millis)));
    }
    auto json = choc::value::createArray(serialized);

    auto parent = blocklist_file_.parent_path();
    if (!parent.empty() && !std::filesystem::exists(parent))
        std::filesystem::create_directories(parent);
    std::ofstream ofs{blocklist_file_};
    if (!ofs)
        return;
    ofs << choc::json::toString(json, true);
    std::cout << "[uapmd] Saved plugin blocklist: " << blocklist_file_ << std::endl;
    syncBrowserFsAsync(blocklist_file_, "plugin blocklist");
}

bool PluginScanToolImpl::canPersistBlocklist() const {
    return !blocklist_file_.empty();
}

bool PluginScanToolImpl::shouldStoreInPluginListCache(const AudioPluginCatalogEntry& entry) const {
    auto formats = formatManager_.formats();
    auto it = std::find_if(formats.begin(), formats.end(), [&](AudioPluginFormat* format) {
        return format && format->name() == entry.format();
    });
    if (it == formats.end())
        return false;

    auto* scanning = (*it)->scanning();
    if (!scanning || !scanning->scanningMayBeSlow())
        return false;

    auto* fileScanning = dynamic_cast<AudioPluginFileOrUrlScanning*>(scanning);
    if (!fileScanning)
        return true;

    auto bundlePath = entry.bundlePath();
    if (isBundleBlocklisted(entry.format(), bundlePath))
        return false;
    return scanning->scanRequiresLoadLibrary(bundlePath);
}

void PluginScanToolImpl::setLastScanError(std::string message) {
    std::lock_guard<std::mutex> lock(stateMutex_);
    lastScanErrorMessage_ = std::move(message);
}

void PluginScanToolImpl::notifyBundleScanStarted(const std::filesystem::path& bundlePath,
                                                             PluginScanObserver* observer) const {
    if (observer && observer->bundleScanStarted)
        observer->bundleScanStarted(bundlePath);
}

void PluginScanToolImpl::notifyBundleScanCompleted(const std::filesystem::path& bundlePath,
                                                               PluginScanObserver* observer) const {
    if (observer && observer->bundleScanCompleted)
        observer->bundleScanCompleted(bundlePath);
}

void PluginScanToolImpl::notifySlowScanStarted(uint32_t totalBundles,
                                                           PluginScanObserver* observer) const {
    if (observer && observer->slowScanStarted)
        observer->slowScanStarted(totalBundles);
}

void PluginScanToolImpl::notifySlowScanCompleted(PluginScanObserver* observer) const {
    if (observer && observer->slowScanCompleted)
        observer->slowScanCompleted();
}

void PluginScanToolImpl::notifyScanError(const std::string& message,
                                                     PluginScanObserver* observer) {
    setLastScanError(message);
    if (observer && observer->errorOccurred)
        observer->errorOccurred(message);
}

bool PluginScanToolImpl::isScanCancellationRequested(PluginScanObserver* observer) const {
    return observer && observer->shouldCancel && observer->shouldCancel();
}

std::unique_ptr<PluginScanTool> PluginScanTool::create() {
    return std::make_unique<PluginScanToolImpl>();
}

} // namespace uapmd_plugin_hosting

// Search path settings
//
// The file is shared by every format rather than being per-format, so that one place
// describes where this installation looks for plugins:
//
//   { "version": 1,
//     "formats": { "JSFX": { "useDefaults": true, "paths": ["/Users/me/jsfx"] } } }
//
// A format that is absent from the file keeps whatever it was constructed with, so adding
// a format later does not need the file to be rewritten.
void uapmd_plugin_hosting::PluginScanToolImpl::loadSearchPathSettings() {
    if (search_path_settings_file_.empty())
        return;
    std::error_code ec;
    if (!std::filesystem::exists(search_path_settings_file_, ec))
        return;

    std::ifstream ifs{search_path_settings_file_};
    if (!ifs)
        return;
    std::ostringstream ss;
    ss << ifs.rdbuf();
    const auto content = ss.str();
    if (content.empty())
        return;

    try {
        auto json = choc::json::parse(content);
        auto view = json.getView();
        if (!view.isObject() || !view.hasObjectMember("formats"))
            return;
        auto formatsView = view["formats"];
        if (!formatsView.isObject())
            return;

        for (auto* format : formatManager_.formats()) {
            if (!format)
                continue;
            auto* scanning = dynamic_cast<AudioPluginFileOrUrlScanning*>(format->scanning());
            if (!scanning)
                continue;
            const auto name = format->name();
            if (!formatsView.hasObjectMember(name))
                continue;
            auto entry = formatsView[name];
            if (!entry.isObject())
                continue;

            if (entry.hasObjectMember("useDefaults")) {
                auto useDefaults = entry["useDefaults"];
                if (useDefaults.isBool())
                    scanning->useDefaultSearchPaths(useDefaults.getBool());
            }
            std::vector<std::string> paths;
            if (entry.hasObjectMember("paths")) {
                auto pathsView = entry["paths"];
                if (pathsView.isArray()) {
                    paths.reserve(pathsView.size());
                    for (auto path : pathsView)
                        if (path.isString())
                            paths.emplace_back(path.getString());
                }
            }
            scanning->setOverrideSearchPaths(std::move(paths));
        }
    } catch (const std::exception& e) {
        std::cerr << "Failed to read plugin search paths: " << e.what() << std::endl;
    } catch (...) {
        std::cerr << "Failed to read plugin search paths: unknown error" << std::endl;
    }
}

void uapmd_plugin_hosting::PluginScanToolImpl::saveSearchPathSettings() {
    if (search_path_settings_file_.empty())
        return;

    auto formats = choc::value::createObject("formats");
    for (auto* format : formatManager_.formats()) {
        if (!format)
            continue;
        auto* scanning = dynamic_cast<AudioPluginFileOrUrlScanning*>(format->scanning());
        if (!scanning)
            continue;
        std::vector<choc::value::Value> paths;
        for (const auto& path : scanning->getOverrideSearchPaths())
            paths.emplace_back(choc::value::createString(path));
        formats.setMember(format->name(),
                          choc::value::createObject("SearchPaths",
                                                    "useDefaults", scanning->useDefaultSearchPaths(),
                                                    "paths", choc::value::createArray(paths)));
    }

    auto json = choc::value::createObject("PluginSearchPaths",
                                          "version", static_cast<int64_t>(1),
                                          "formats", formats);

    auto parent = search_path_settings_file_.parent_path();
    if (!parent.empty() && !std::filesystem::exists(parent))
        std::filesystem::create_directories(parent);
    std::ofstream ofs{search_path_settings_file_};
    if (!ofs)
        return;
    ofs << choc::json::toString(json, true);
    ofs.close();
    syncBrowserFsAsync(search_path_settings_file_, "plugin search paths");
}
