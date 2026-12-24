#include "PluginFormatAAP.hpp"
#include "detail/plugin-format-aap.hpp"

#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>

#include <aap/core/host/plugin-client-system.h>
#include <aap/core/host/android/audio-plugin-host-android.h>

#if UAPMD_HAS_ARA
#include <aap/ara/registry.h>
#endif

namespace remidy {

namespace {
constexpr std::chrono::milliseconds TEARDOWN_TIMEOUT{1000};
constexpr std::chrono::milliseconds OVERDUE_TEARDOWN_TIMEOUT{50};
}

std::unique_ptr<PluginFormatAAP>
PluginFormatAAP::create() {
    return std::make_unique<PluginFormatAAPImpl>();
}

PluginFormatAAPImpl::PluginFormatAAPImpl() {
#if UAPMD_HAS_ARA
    aap::ara::addToRegistry(*aap::xs::AAPXSDefinitionRegistry::getStandardExtensions());
#endif
    plugin_list_snapshot = aap::PluginListSnapshot::queryServices();
    // FIXME: retrieve serviceConnectorInstanceId, not 0
    plugin_client_connections = aap::getPluginConnectionListByConnectorInstanceId(0, true);
    android_host = std::make_shared<aap::PluginClient>(plugin_client_connections, &plugin_list_snapshot);
}

void PluginFormatAAPImpl::destroyInstance(aap::PluginInstance* instance) {
    if (!android_host || !instance)
        return;
    if (instance->isOnExtensionWorkerThread()) {
        // It defers the teardown until that worker has returned, so there is nothing to wait for.
        android_host->destroyInstance(instance);
        return;
    }
    // The service may need its own main thread to destroy the plug-in, so the Binder call does not
    // return while that thread is frozen. It must not take the host's main thread with it.
    struct Teardown {
        std::mutex mutex;
        std::condition_variable finished_condition;
        bool finished{false};
        bool overdue{false};
    };
    auto teardown = std::make_shared<Teardown>();
    std::thread([host = android_host, instance, teardown, overdueCount = overdue_teardowns_] {
        host->destroyInstance(instance);
        std::lock_guard lock(teardown->mutex);
        teardown->finished = true;
        if (teardown->overdue)
            overdueCount->fetch_sub(1);
        teardown->finished_condition.notify_one();
    }).detach();

    // With one already overdue, closing a project must not wait again for each of its instances.
    const auto timeout = overdue_teardowns_->load() > 0 ? OVERDUE_TEARDOWN_TIMEOUT : TEARDOWN_TIMEOUT;
    std::unique_lock lock(teardown->mutex);
    if (teardown->finished_condition.wait_for(lock, timeout, [&] { return teardown->finished; }))
        return;
    teardown->overdue = true;
    overdue_teardowns_->fetch_add(1);
    Logger::global()->logWarning("An AAP plug-in service is not responding. Its instance is released in the background.");
}

const aap::PluginInformation *
findPluginInformationFrom(PluginCatalogEntry *info) {
    auto list = aap::PluginListSnapshot::queryServices();
    return list.getPluginInformation(info->pluginId());
}

void PluginFormatAAPImpl::createInstance(PluginCatalogEntry *info,
                                             PluginFormat::PluginInstantiationOptions options,
                                             std::function<void(std::unique_ptr<PluginInstance>,
                                                                std::string)> callback) {
    (void) options;
    const aap::PluginInformation* pluginInfo = findPluginInformationFrom(info);

    if (pluginInfo == nullptr) {
        std::string error = std::format("Android Audio Plugin {} was not found.", info->displayName());
        callback(nullptr, error);
    } else {
        // If the plugin service is not connected yet, then connect asynchronously with the callback
        // that processes instancing and invoke user callback (PluginCreationCallback).
        auto resolveCreatedInstance = [this, info](size_t previousInstanceCount, int32_t instanceID) -> aap::PluginInstance* {
            auto matches = [info, instanceID](aap::PluginInstance* instance) {
                return instance &&
                       instance->getInstanceId() == instanceID &&
                       instance->getPluginInformation() &&
                       instance->getPluginInformation()->getPluginID() == info->pluginId();
            };

            if (android_host->getInstanceCount() > previousInstanceCount) {
                auto* created = android_host->getInstanceByIndex(static_cast<int32_t>(previousInstanceCount));
                if (matches(created))
                    return created;
            }

            return android_host->getInstance(info->pluginId().c_str(), instanceID);
        };

        std::function<void(size_t,int32_t,std::string&)> aapCallback = [this, info, callback, resolveCreatedInstance](size_t previousInstanceCount, int32_t instanceID, std::string& error) {
            if (error.empty()) {
                auto androidInstance = resolveCreatedInstance(previousInstanceCount, instanceID);
                if (!androidInstance) {
                    callback(nullptr, std::format("Created AAP instance {} did not match plugin {}.", instanceID, info->pluginId()));
                    return;
                }
                callback(std::make_unique<PluginInstanceAAP>(this, info, androidInstance), "");
            } else
                callback(nullptr, error);
        };
        // FIXME: just like LV2, we have to pass initial sample rate at instantiation time,
        //  which does not match what remidy passes at `createInstance()` (it is passed at `configure()`).
        //  Until then, we have to pass a stub value.
        int sampleRate = (int) 48000;
        auto identifier = pluginInfo->getPluginID();
        auto service = plugin_client_connections->getServiceHandleForConnectedPlugin(pluginInfo->getPluginPackageName(), pluginInfo->getPluginLocalName());
        if (service != nullptr) {
            auto previousInstanceCount = android_host->getInstanceCount();
            auto result = android_host->createInstance(identifier, true);
            aapCallback(previousInstanceCount, result.value, result.error);
        } else {
            std::function<void(std::string&)> cb = [identifier,aapCallback,this](std::string& error) {
                if (error.empty()) {
                    auto previousInstanceCount = android_host->getInstanceCount();
                    auto result = android_host->createInstance(identifier, true);
                    aapCallback(previousInstanceCount, result.value, result.error);
                }
                else
                    aapCallback(android_host->getInstanceCount(), -1, error);
            };
            aap::PluginClientSystem::getInstance()->ensurePluginServiceConnected(plugin_client_connections, pluginInfo->getPluginPackageName(), cb);
        }
    }
}

std::vector<PluginCatalogEntry>
PluginScanningAAP::getAllFastScannablePlugins() {
    std::vector<PluginCatalogEntry> ret{};
    auto infos = aap::PluginClientSystem::getInstance()->getInstalledPlugins();
    for (auto* plugin : infos) {
        PluginCatalogEntry e{};
        std::string format = owner->name();
        e.format(format);
        std::string id = plugin->getPluginID();
        e.pluginId(id);
        e.displayName(plugin->getDisplayName());
        e.vendorName(plugin->getDeveloperName());
        e.bundlePath(std::filesystem::path{plugin->getPluginPackageName()});
        ret.push_back(std::move(e));
    }
    return ret;
}

void PluginScanningAAP::startSlowPluginScan(std::function<void(PluginCatalogEntry entry)> /*pluginFound*/,
                                                    PluginScanCompletedCallback scanCompleted) {
    if (scanCompleted)
        scanCompleted("");
}

} // namespace remidy
