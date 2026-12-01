#include <cstdint>
#include "remidy/remidy.hpp"
#include <aap/plugin-meta-info.h>
#include "PluginFormatAAP.hpp"

std::vector<uint8_t>
remidy::PluginInstanceAAP::StateSupport::getState(StateContextType stateContextType,
                                                  bool includeUiState) {
    return captureState().first;
}

std::pair<std::vector<uint8_t>, std::string>
remidy::PluginInstanceAAP::StateSupport::captureState() {
    std::lock_guard lock(state_mutex_);
    auto result = owner->aapInstance()->getStandardExtensions().getState();
    if (!result.isOk()) {
        if (last_state_.empty() &&
            (result.error == "state extension unavailable" || result.error == "state extension not implemented"))
            return {{}, {}};
        return {last_state_, std::move(result.error)};
    }
    const auto& state = result.value;
    if (state.data_size > 0 && !state.data)
        return {last_state_, "No state data was returned"};
    if (dynamic_cast<aap::RemotePluginInstance*>(owner->aapInstance()) &&
        state.data_size > static_cast<size_t>(STATE_SHARED_MEMORY_SIZE))
        return {last_state_, "Invalid state size"};
    last_state_.resize(state.data_size);
    if (state.data_size > 0)
        memcpy(last_state_.data(), state.data, state.data_size);
    return {last_state_, {}};
}

void remidy::PluginInstanceAAP::StateSupport::setState(std::vector<uint8_t>& state,
                                                       StateContextType stateContextType,
                                                       bool includeUiState) {
    restoreState(state);
}

std::string remidy::PluginInstanceAAP::StateSupport::restoreState(std::vector<uint8_t>& state) {
    std::lock_guard lock(state_mutex_);
    aap_state_t stateObj;
    stateObj.data = state.data();
    stateObj.data_size = state.size();
    // AAP does not support stateContextType and includeUiState.
    auto result = owner->aapInstance()->getStandardExtensions().setState(stateObj);
    if (result.isOk())
        last_state_ = state;
    return std::move(result.error);
}

void remidy::PluginInstanceAAP::StateSupport::requestState(
        StateContextType stateContextType,
        bool includeUiState,
        void* callbackContext,
        std::function<void(std::vector<uint8_t> state, std::string error, void* callbackContext)> receiver) {
    queue_.enqueueRequest(callbackContext, std::move(receiver),
                          [this](std::function<bool()> isCancelled,
                                                                    std::function<void(std::vector<uint8_t> state, std::string error)> finish) mutable {
                              if (isCancelled()) {
                                  finish({}, "instance destroyed");
                                  return;
                              }
                              auto [state, error] = captureState();
                              finish(std::move(state), std::move(error));
                          });
}

void remidy::PluginInstanceAAP::StateSupport::loadState(
        std::vector<uint8_t> state,
        StateContextType stateContextType,
        bool includeUiState,
        void* callbackContext,
        std::function<void(std::string error, void* callbackContext)> completed) {
    queue_.enqueueLoad(callbackContext, std::move(completed),
                       [this, state = std::move(state)](std::function<bool()> isCancelled,
                                                                                           std::function<void(std::string error)> finish) mutable {
                           if (isCancelled()) {
                               finish("instance destroyed");
                               return;
                           }
                           finish(restoreState(state));
                       });
}
