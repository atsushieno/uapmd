#pragma once

#include <chrono>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "remidy/remidy.hpp"
#include "../plugin-api/AudioPluginFormat.hpp"

namespace uapmd_plugin_hosting {
    using namespace remidy;

    // Where this installation keeps the files it owns: the plugin list cache, the
    // blocklist, the search path settings, and anything a plugin format needs to write.
    //
    // Desktop and the web work this out for themselves. Android and iOS cannot: the
    // location belongs to the application sandbox and only the platform layer knows it, so
    // the application sets it before anything that writes is constructed. Setting it after
    // a PluginScanTool exists does not move that tool's files.
    //
    // An empty path means there is nowhere writable, which is a supported state: nothing
    // is cached, nothing persists, and scanning simply runs again next launch.
    void applicationDataDirectory(std::filesystem::path path);
    const std::filesystem::path& applicationDataDirectory();
    // Call after writing there: a browser keeps those files only once they are saved to its storage. No-op elsewhere.
    void persistApplicationData();
    // Where data that can be produced again may be kept, which the platform may purge; empty when unknown.
    void applicationCacheDirectory(std::filesystem::path path);
    const std::filesystem::path& applicationCacheDirectory();

    enum class ScanMode {
        InProcess,
        Remote
    };
    struct PluginScanObserver {
        std::function<void(uint32_t totalBundles)> slowScanStarted{};
        std::function<void(const std::filesystem::path& bundlePath)> bundleScanStarted{};
        std::function<void(const std::filesystem::path& bundlePath)> bundleScanCompleted{};
        std::function<void()> slowScanCompleted{};
        std::function<void(const std::string& message)> errorOccurred{};
        std::function<bool()> shouldCancel{};
    };

    struct BlocklistEntry {
        std::string id;
        std::string format;
        std::string pluginId;
        std::string reason;
        std::chrono::system_clock::time_point timestamp;
    };

    class PluginScanTool {
    public:
        virtual ~PluginScanTool() = default;
        static std::unique_ptr<PluginScanTool> create();

        virtual AudioPluginCatalog& catalog() = 0;
        virtual const AudioPluginCatalog& catalog() const = 0;

        virtual std::vector<AudioPluginCatalogEntry*> filterByFormat(std::vector<AudioPluginCatalogEntry*> entries,
                                                                     std::string format) = 0;

        virtual std::vector<AudioPluginFormat*> formats() = 0;
        // Adds an application-provided plugin format. The caller keeps ownership and must
        // keep the format alive for as long as this scan tool is used.
        virtual void addFormat(AudioPluginFormat* item) = 0;

        virtual std::filesystem::path& pluginListCacheFile() = 0;

        // Where the user's plugin search paths are kept, beside the plugin list cache and
        // the blocklist. It is empty on platforms with no writable location of their own.
        virtual std::filesystem::path& searchPathSettingsFile() = 0;
        // Applies the stored search paths to every format that has any. Call it after the
        // formats are registered and before the first scan, because a format reads its
        // search paths when it enumerates.
        virtual void loadSearchPathSettings() = 0;
        // Records the search paths every format currently has. Changing them afterwards
        // needs a rescan: dropping a location has to drop its plugins from the catalog.
        virtual void saveSearchPathSettings() = 0;
        virtual void performPluginScanning(bool requireFastScanning,
                                           ScanMode mode = ScanMode::InProcess,
                                           bool forceRescan = false,
                                           double bundleTimeoutSeconds = 0.0,
                                           PluginScanObserver* observer = nullptr) = 0;
        virtual void performPluginScanning(bool requireFastScanning,
                                           std::filesystem::path& pluginListCacheFile,
                                           ScanMode mode = ScanMode::InProcess,
                                           bool forceRescan = false,
                                           double bundleTimeoutSeconds = 0.0,
                                           PluginScanObserver* observer = nullptr) = 0;
        virtual void savePluginListCache() = 0;
        virtual void savePluginListCache(std::filesystem::path& fileToSave) = 0;
        virtual void flushBlocklist() = 0;

        virtual std::vector<BlocklistEntry> blocklistEntries() const = 0;
        virtual bool unblockBundle(const std::string& entryId) = 0;
        virtual void clearBlocklist() = 0;
        virtual void addToBlocklist(const std::string& formatName, const std::string& pluginId, const std::string& reason) = 0;
        virtual std::string lastScanError() const = 0;

        virtual bool safeToInstantiate(AudioPluginFormat* format, AudioPluginCatalogEntry* entry) = 0;
        virtual bool shouldCreateInstanceOnUIThread(AudioPluginFormat* format, AudioPluginCatalogEntry* entry) = 0;
        virtual bool isBundleBlocklisted(const std::string& formatName, const std::filesystem::path& bundlePath) const = 0;

        friend class InProcessScanSessionManager;
        friend class RemoteScanSessionManager;

    protected:
        virtual void mergeScanResults(std::vector<AudioPluginCatalogEntry> results) = 0;
        virtual void notifyBundleScanStarted(const std::filesystem::path& bundlePath,
                                             PluginScanObserver* observer) const = 0;
        virtual void notifyBundleScanCompleted(const std::filesystem::path& bundlePath,
                                               PluginScanObserver* observer) const = 0;
        virtual void notifySlowScanStarted(uint32_t totalBundles, PluginScanObserver* observer) const = 0;
        virtual void notifySlowScanCompleted(PluginScanObserver* observer) const = 0;
        virtual void notifyScanError(const std::string& message, PluginScanObserver* observer) = 0;
        virtual bool isScanCancellationRequested(PluginScanObserver* observer) const = 0;
    };
}
