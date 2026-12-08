#include "StepSequencerEditor.hpp"
#include "Playhead.hpp"
#include "TouchInput.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <format>
#include <string_view>
#include <unordered_map>
#include <utility>

#include <imgui.h>
#include "SharedTheme.hpp"
#include <umppi/umppi.hpp>

namespace uapmd_app_gui {

constexpr int StepSequencerEditor::kDivisions[kDivisionCount];

namespace {

constexpr std::string_view loopMarker = "uapmd.step-loop-end:v1";
constexpr std::string_view gridMarker = "uapmd.step-grid:v1";

struct StepMetadata {
    uint64_t loop_ticks{};
    uint64_t grid_ticks{};
    uint64_t end_ticks{};
    uint32_t stream{};
    bool valid{false};
    std::vector<size_t> packet_indices;
};

StepMetadata readStepMetadata(const ClipPreview::RawMidiData& raw) {
    StepMetadata result;
    std::vector<std::pair<uint32_t, uint64_t>> boundaries;
    std::vector<std::pair<uint32_t, uint64_t>> grids;
    struct TextMessage {
        uint64_t tick{};
        std::string text;
        std::vector<size_t> packet_indices;
    };
    std::unordered_map<uint32_t, TextMessage> messages;
    for (size_t i = 0; i < raw.umpEvents.size();) {
        const uint32_t header = raw.umpEvents[i];
        const umppi::Ump ump(header);
        const auto wordCount = static_cast<size_t>(std::max(1, ump.getSizeInInts()));
        if (wordCount > raw.umpEvents.size() - i)
            break;
        if (ump.getMessageType() == umppi::MessageType::FLEX_DATA && wordCount == 4 &&
            ((header >> 8) & 0xFFu) == umppi::FlexDataStatusBank::METADATA_TEXT &&
            ((header >> 20) & 3u) <= umppi::FlexDataAddress::GROUP) {
            // Reassemble text packets independently by group, address, channel and status.
            const uint32_t key = header & 0x0F3FFFFFu;
            const auto format = (header >> 22) & 3u;
            const uint64_t tick = i < raw.tickTimestamps.size() ? raw.tickTimestamps[i] : 0;
            if (format == 0 || format == 1)
                messages[key] = {tick, {}, {}};
            auto message = messages.find(key);
            if (message != messages.end()) {
                auto& text = message->second.text;
                message->second.packet_indices.push_back(i);
                for (size_t word = 1; word < 4; ++word)
                    for (int shift = 24; shift >= 0; shift -= 8)
                        text.push_back(static_cast<char>((raw.umpEvents[i + word] >> shift) & 0xFFu));
                const bool finalPacket = format == 0 || format == 3;
                if (finalPacket)
                    while (!text.empty() && text.back() == '\0')
                        text.pop_back();
                if (finalPacket && (text == loopMarker || text == gridMarker) &&
                    message->second.tick == tick) {
                    result.packet_indices.insert(result.packet_indices.end(),
                        message->second.packet_indices.begin(), message->second.packet_indices.end());
                    if (tick > 0) {
                        if (text == loopMarker) {
                            boundaries.emplace_back(key, tick);
                            if (result.loop_ticks == 0 || tick < result.loop_ticks) {
                                result.loop_ticks = tick;
                                result.stream = key;
                            }
                            result.end_ticks = std::max(result.end_ticks, tick);
                        } else {
                            grids.emplace_back(key, tick);
                            result.grid_ticks = tick;
                        }
                    }
                }
                if (finalPacket || message->second.tick != tick ||
                    (loopMarker.substr(0, text.size()) != text && gridMarker.substr(0, text.size()) != text))
                    messages.erase(message);
            }
        }
        i += wordCount;
    }
    // Loop-only clips may omit later boundary markers. Recover their baked extent.
    if (result.loop_ticks > 0 && grids.empty() && !raw.tickTimestamps.empty()) {
        const auto extent = *std::max_element(raw.tickTimestamps.begin(), raw.tickTimestamps.end());
        const auto repetitions = extent / result.loop_ticks + (extent % result.loop_ticks != 0);
        if (repetitions > 64)
            return result;
        result.end_ticks = std::max(result.end_ticks, repetitions * result.loop_ticks);
    }
    result.valid = result.loop_ticks > 0 && result.end_ticks % result.loop_ticks == 0 &&
        result.end_ticks / result.loop_ticks <= 64 &&
        (result.grid_ticks == 0 || (result.loop_ticks % result.grid_ticks == 0 &&
                                   result.loop_ticks / result.grid_ticks <= 128));
    for (const auto& [stream, tick] : boundaries)
        if (stream != result.stream || tick % result.loop_ticks != 0)
            result.valid = false;
    for (const auto& [stream, tick] : grids)
        if (stream != result.stream || tick != result.grid_ticks)
            result.valid = false;
    // Do not silently open metadata that the current grid controls cannot represent.
    bool supportedGrid = false;
    for (uint32_t division = 1; division <= 32; division *= 2) {
        const auto ticks = std::max<uint64_t>(1, raw.tickResolution / division);
        if ((result.grid_ticks == 0 || result.grid_ticks == ticks) &&
            result.loop_ticks > 0 && result.loop_ticks % ticks == 0 && result.loop_ticks / ticks <= 128)
            supportedGrid = true;
    }
    result.valid &= supportedGrid;
    return result;
}

const char* gmDrumName(uint8_t note) {
    switch (note) {
        case 35: return "Acoustic Bass Drum";
        case 36: return "Bass Drum 1";
        case 37: return "Side Stick";
        case 38: return "Acoustic Snare";
        case 39: return "Hand Clap";
        case 40: return "Electric Snare";
        case 41: return "Low Floor Tom";
        case 42: return "Closed Hi-Hat";
        case 43: return "High Floor Tom";
        case 44: return "Pedal Hi-Hat";
        case 45: return "Low Tom";
        case 46: return "Open Hi-Hat";
        case 47: return "Low-Mid Tom";
        case 48: return "Hi-Mid Tom";
        case 49: return "Crash Cymbal 1";
        case 50: return "High Tom";
        case 51: return "Ride Cymbal 1";
        case 52: return "Chinese Cymbal";
        case 53: return "Ride Bell";
        case 54: return "Tambourine";
        case 55: return "Splash Cymbal";
        case 56: return "Cowbell";
        case 57: return "Crash Cymbal 2";
        case 58: return "Vibraslap";
        case 59: return "Ride Cymbal 2";
        case 60: return "Hi Bongo";
        case 61: return "Low Bongo";
        case 62: return "Mute Hi Conga";
        case 63: return "Open Hi Conga";
        case 64: return "Low Conga";
        case 65: return "High Timbale";
        case 66: return "Low Timbale";
        case 67: return "High Agogo";
        case 68: return "Low Agogo";
        case 69: return "Cabasa";
        case 70: return "Maracas";
        case 71: return "Short Whistle";
        case 72: return "Long Whistle";
        case 73: return "Short Guiro";
        case 74: return "Long Guiro";
        case 75: return "Claves";
        case 76: return "Hi Wood Block";
        case 77: return "Low Wood Block";
        case 78: return "Mute Cuica";
        case 79: return "Open Cuica";
        case 80: return "Mute Triangle";
        case 81: return "Open Triangle";
        default: return nullptr;
    }
}

std::string noteLabel(uint8_t note, bool includeDrumName) {
    static constexpr const char* names[] = {"C", "C#", "D", "D#", "E", "F",
                                             "F#", "G", "G#", "A", "A#", "B"};
    auto label = std::format("{}{} ({})", names[note % 12], static_cast<int>(note / 12) - 1,
                             static_cast<int>(note));
    if (includeDrumName)
        return std::format("{}  {}", label, gmDrumName(note));
    return label;
}

ImVec4 noteColor(uint8_t note) {
    static constexpr ImVec4 colors[] = {
        {0.30f, 0.66f, 0.87f, 1.0f}, {0.37f, 0.75f, 0.62f, 1.0f},
        {0.76f, 0.63f, 0.31f, 1.0f}, {0.78f, 0.45f, 0.53f, 1.0f},
        {0.58f, 0.52f, 0.84f, 1.0f}, {0.36f, 0.70f, 0.72f, 1.0f},
        {0.72f, 0.58f, 0.70f, 1.0f}, {0.63f, 0.70f, 0.38f, 1.0f},
    };
    return colors[note % IM_ARRAYSIZE(colors)];
}

ImVec4 dimmed(ImVec4 color, float factor) {
    color.x *= factor;
    color.y *= factor;
    color.z *= factor;
    return color;
}

} // namespace

void StepSequencerEditor::showClip(int32_t trackIndex, int32_t clipId,
                                   const std::string& clipName,
                                   std::shared_ptr<ClipPreview> preview) {
    state_ = State{};
    state_.trackIndex = trackIndex;
    state_.clipId = clipId;
    state_.clipName = clipName;
    state_.preview = std::move(preview);
    state_.visible = true;
    state_.pendingOriginWarning = !state_.preview || !state_.preview->rawMidiData ||
        !readStepMetadata(*state_.preview->rawMidiData).valid;
    if (!state_.pendingOriginWarning)
        resetFromPreview(true, true);
}

void StepSequencerEditor::resetFromPreview(bool focusDrumRoot, bool restoreSettings) {
    state_.tickResolution = state_.preview && state_.preview->rawMidiData
        ? std::max(1u, state_.preview->rawMidiData->tickResolution) : 480u;
    const auto metadata = state_.preview && state_.preview->rawMidiData
        ? readStepMetadata(*state_.preview->rawMidiData) : StepMetadata{};
    if (restoreSettings && metadata.valid) {
        // The grid marker disambiguates sparse and empty patterns. For older
        // loop-only clips, use the finest supported grid that fits the pattern.
        for (int division = kDivisionCount - 1; division >= 0; --division) {
            const auto ticks = std::max<uint64_t>(1, state_.tickResolution / kDivisions[division]);
            if ((metadata.grid_ticks == 0 || ticks == metadata.grid_ticks) &&
                metadata.loop_ticks % ticks == 0 && metadata.loop_ticks / ticks <= 128) {
                state_.divisionIndex = division;
                state_.patternSteps = static_cast<int>(metadata.loop_ticks / ticks);
                break;
            }
        }
        state_.repetitions = static_cast<int>(metadata.end_ticks / metadata.loop_ticks);
        state_.group = static_cast<uint8_t>((metadata.stream >> 24) & 0xFu);
        state_.channel = static_cast<uint8_t>((metadata.stream >> 16) & 0xFu);
    }
    if (restoreSettings && state_.preview)
        for (const auto& note : state_.preview->midiNotes)
            if (note.note < 35 || note.note > 81)
                state_.noteSet = NoteSet::AllNotes;
    rebuildLanes();
    state_.focusDrumRoot = focusDrumRoot && state_.noteSet == NoteSet::GmDrums;
    state_.dirty = false;
    state_.status.clear();

    if (!state_.preview || !state_.preview->rawMidiData)
        return;

    const auto& raw = *state_.preview->rawMidiData;
    if (!metadata.valid || ((metadata.stream >> 20) & 3u) == umppi::FlexDataAddress::GROUP)
        for (const auto& note : state_.preview->midiNotes) {
            if (note.noteOnWordIdx >= raw.umpEvents.size())
                continue;
            const auto group = static_cast<uint8_t>((raw.umpEvents[note.noteOnWordIdx] >> 24) & 0xFu);
            if (metadata.valid && group != state_.group)
                continue;
            state_.channel = note.channel;
            state_.group = group;
            break;
        }
    for (const auto& note : state_.preview->midiNotes) {
        if (note.noteOnWordIdx >= raw.tickTimestamps.size() || note.channel != state_.channel)
            continue;
        if (note.noteOnWordIdx >= raw.umpEvents.size() ||
            static_cast<uint8_t>((raw.umpEvents[note.noteOnWordIdx] >> 24) & 0xFu) != state_.group)
            continue;
        auto lane = std::find_if(state_.lanes.begin(), state_.lanes.end(), [&note](const auto& candidate) {
            return candidate.note == note.note;
        });
        if (lane == state_.lanes.end())
            continue;
        const uint64_t startTick = raw.tickTimestamps[note.noteOnWordIdx];
        if (metadata.valid && startTick >= metadata.loop_ticks)
            continue;
        const uint64_t offTick = note.noteOffWordIdx < raw.tickTimestamps.size()
            ? raw.tickTimestamps[note.noteOffWordIdx] : startTick + stepTicks();
        const size_t index = static_cast<size_t>(std::llround(
            static_cast<double>(startTick) / static_cast<double>(stepTicks())));
        if (index >= lane->steps.size())
            continue;
        auto& step = lane->steps[index];
        step.active = true;
        step.velocity = note.velocity;
        step.gate = std::clamp(static_cast<float>(offTick - startTick) /
                               static_cast<float>(stepTicks()), 0.05f, 1.0f);
        if (note.noteOnWordIdx + 1 < raw.umpEvents.size()) {
            step.attributeType = static_cast<uint8_t>(raw.umpEvents[note.noteOnWordIdx] & 0xFFu);
            step.attributeValue = static_cast<uint16_t>(raw.umpEvents[note.noteOnWordIdx + 1] & 0xFFFFu);
        }
    }
}

void StepSequencerEditor::rebuildLanes() {
    state_.lanes.clear();
    const int first = state_.noteSet == NoteSet::GmDrums ? 81 : 127;
    const int last = state_.noteSet == NoteSet::GmDrums ? 35 : 0;
    for (int note = first; note >= last; --note)
        state_.lanes.push_back({static_cast<uint8_t>(note),
                                std::vector<Step>(static_cast<size_t>(std::max(1, state_.patternSteps)))});
}

void StepSequencerEditor::resizeLanes(int patternSteps) {
    for (auto& lane : state_.lanes)
        lane.steps.resize(static_cast<size_t>(std::max(1, patternSteps)));
}

uint64_t StepSequencerEditor::stepTicks() const {
    const auto division = kDivisions[std::clamp(state_.divisionIndex, 0, kDivisionCount - 1)];
    return std::max<uint64_t>(1, static_cast<uint64_t>(state_.tickResolution) /
                                 static_cast<uint64_t>(division));
}

uint64_t StepSequencerEditor::patternTicks() const {
    return stepTicks() * static_cast<uint64_t>(std::max(1, state_.patternSteps));
}

void StepSequencerEditor::render(const RenderContext& context) {
    if (state_.visible && state_.pendingOriginWarning) {
        constexpr auto title = "Clip not from Step Sequencer##StepSequencerOrigin";
        if (!ImGui::IsPopupOpen(title))
            ImGui::OpenPopup(title);
        if (ImGui::BeginPopupModal(title, nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
            ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + 460.0f * context.uiScale);
            ImGui::Text("\"%s\" has no step sequencer Flex Data metadata and is not recognized "
                        "as originating from the step sequencer.", state_.clipName.c_str());
            ImGui::Spacing();
            ImGui::TextUnformatted("Edits apply immediately and may discard unsupported notes or other "
                                   "clip data. Opening alone will not change the clip.");
            ImGui::PopTextWrapPos();
            ImGui::Spacing();
            if (remidy_imgui::metalButton("Close without changes") || ImGui::IsKeyPressed(ImGuiKey_Escape)) {
                state_.visible = false;
                state_.pendingOriginWarning = false;
                ImGui::CloseCurrentPopup();
            }
            ImGui::SetItemDefaultFocus();
            ImGui::SameLine();
            if (remidy_imgui::metalButton("Open anyway")) {
                state_.pendingOriginWarning = false;
                resetFromPreview(true, true);
                ImGui::CloseCurrentPopup();
            }
            ImGui::EndPopup();
        }
        return;
    }
    if (state_.visible)
        renderWindow(context);
}

void StepSequencerEditor::renderWindow(const RenderContext& context) {
    bool open = state_.visible;
    const auto title = std::format("Step Sequencer - {}###StepSequencer{}_{}",
                                   state_.clipName, state_.trackIndex, state_.clipId);
    ImGui::SetNextWindowSize(ImVec2(900.0f * context.uiScale, 620.0f * context.uiScale),
                             ImGuiCond_FirstUseEver);
    if (ImGui::Begin(title.c_str(), &open)) {
        if (!ImGui::GetIO().MouseDown[ImGuiMouseButton_Left])
            state_.longPressOpened = false;
        if (state_.pendingSliderClick != InlineEditor::None &&
            ImGui::GetTime() - state_.pendingSliderClickTime > ImGui::GetIO().MouseDoubleClickTime)
            state_.pendingSliderClick = InlineEditor::None;
        ImGui::Text("Pattern: %d steps at 1/%d", state_.patternSteps,
                    kDivisions[std::clamp(state_.divisionIndex, 0, kDivisionCount - 1)]);
        ImGui::SameLine();
        ImGui::TextDisabled("Loop repetitions: %d", state_.repetitions);

        bool changed = false;
        bool editedThisFrame = false;
        int noteSet = state_.noteSet == NoteSet::GmDrums ? 0 : 1;
        const char* noteSetLabels[] = {"GM Drums", "All Notes"};
        ImGui::SetNextItemWidth(110.0f * context.uiScale);
        if (remidy_imgui::metalCombo("Note set", &noteSet, noteSetLabels, IM_ARRAYSIZE(noteSetLabels))) {
            state_.noteSet = noteSet == 0 ? NoteSet::GmDrums : NoteSet::AllNotes;
            resetFromPreview(true);
        }
        ImGui::SameLine();
        ImGui::SetNextItemWidth(75.0f * context.uiScale);
        changed |= remidy_imgui::metalSliderInt("Steps", &state_.patternSteps, 1, 128);
        ImGui::SameLine();
        ImGui::SetNextItemWidth(75.0f * context.uiScale);
        changed |= remidy_imgui::metalSliderInt("Repetitions", &state_.repetitions, 1, 64);

        const char* divisionLabels[] = {"1/1", "1/2", "1/4", "1/8", "1/16", "1/32"};
        ImGui::SetNextItemWidth(80.0f * context.uiScale);
        if (remidy_imgui::metalCombo("Division", &state_.divisionIndex, divisionLabels, kDivisionCount))
            changed = true;
        ImGui::SameLine();
        ImGui::SetNextItemWidth(90.0f * context.uiScale);
        if (remidy_imgui::metalSliderFloat("Default Velocity", &state_.defaultVelocity, 0.0f, 1.0f)) {
            state_.dirty = true;
            editedThisFrame = true;
        }
        ImGui::SameLine();
        ImGui::SetNextItemWidth(90.0f * context.uiScale);
        if (remidy_imgui::metalSliderFloat("Default Gate", &state_.defaultGate, 0.05f, 1.0f)) {
            state_.dirty = true;
            editedThisFrame = true;
        }
        if (changed) {
            resizeLanes(state_.patternSteps);
            state_.dirty = true;
            editedThisFrame = true;
        }

        ImGui::Separator();
        const auto loopTicks = patternTicks();
        ImGui::Text("Pattern length: %llu ticks | Expanded length: %llu ticks",
                    static_cast<unsigned long long>(loopTicks),
                    static_cast<unsigned long long>(loopTicks * state_.repetitions));
        std::optional<double> playbackStep;
        if (context.clipPlaybackBeat) {
            if (const auto beat = context.clipPlaybackBeat(state_.trackIndex, state_.clipId)) {
                const double tick = *beat * state_.tickResolution;
                if (tick >= 0.0 && tick < loopTicks * state_.repetitions)
                    playbackStep = std::fmod(tick, static_cast<double>(loopTicks)) / stepTicks();
            }
        }
        const float velocityPanelHeight = 140.0f * context.uiScale;
        ImGui::BeginChild("##StepSequencerLanes",
                          ImVec2(0.0f, -velocityPanelHeight - ImGui::GetFrameHeightWithSpacing() * 2.0f),
                          true, ImGuiWindowFlags_HorizontalScrollbar);
        const float labelWidth = 190.0f * context.uiScale;
        const float buttonSize = 26.0f * context.uiScale;
        const float cellSpacing = 2.0f * context.uiScale;
        const float stepWidth = buttonSize + cellSpacing;
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(cellSpacing, cellSpacing));
        if (state_.focusDrumRoot) {
            // MIDI 36 (C2) is the usual kick-drum root for a GM pattern.
            ImGui::SetScrollY(static_cast<float>(81 - 36) *
                              (buttonSize + ImGui::GetStyle().ItemSpacing.y));
            state_.focusDrumRoot = false;
        }
        ImGui::TextUnformatted("Note");
        ImGui::SameLine(labelWidth);
        const ImVec2 stepsOrigin = ImGui::GetCursorScreenPos();
        for (int i = 0; i < state_.patternSteps; ++i) {
            ImGui::Text("%d", i + 1);
            if (i + 1 < state_.patternSteps)
                ImGui::SameLine(labelWidth + (i + 1) * stepWidth);
        }
        ImGui::Separator();
        bool inlineEditorVisible = false;
        for (auto& lane : state_.lanes) {
            ImGui::PushID(lane.note);
            const auto label = noteLabel(lane.note, state_.noteSet == NoteSet::GmDrums);
            ImGui::AlignTextToFramePadding();
            ImGui::TextColored(noteColor(lane.note), "%s", label.c_str());
            ImGui::SameLine(labelWidth);
            for (int i = 0; i < state_.patternSteps; ++i) {
                auto& step = lane.steps[static_cast<size_t>(i)];
                ImGui::PushID(i);
                const auto laneColor = noteColor(lane.note);
                const auto baseColor = step.active ? dimmed(laneColor, 0.88f) : dimmed(laneColor, 0.24f);
                const auto hoverColor = step.active ? laneColor : dimmed(laneColor, 0.38f);
                const auto heldColor = step.active ? dimmed(laneColor, 0.68f) : dimmed(laneColor, 0.18f);
                ImGui::PushStyleColor(ImGuiCol_Button, baseColor);
                ImGui::PushStyleColor(ImGuiCol_ButtonHovered, hoverColor);
                ImGui::PushStyleColor(ImGuiCol_ButtonActive, heldColor);
                if (remidy_imgui::metalButton("##step", ImVec2(buttonSize, buttonSize))) {
                    step.active = !step.active;
                    if (step.active) {
                        step.velocity = state_.defaultVelocity;
                        step.gate = state_.defaultGate;
                    }
                    state_.dirty = true;
                    editedThisFrame = true;
                }
                ImGui::PopStyleColor(3);
                const bool stepHovered = ImGui::IsItemHovered();
                const bool openOnDoubleClick = stepHovered &&
                    ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left);
                const bool openOnLongPress = kLongPressOpensContextMenu && ImGui::IsItemActive() &&
                    ImGui::GetIO().MouseDownDuration[ImGuiMouseButton_Left] >= 0.5f &&
                    !state_.longPressOpened;
                if (openOnDoubleClick || openOnLongPress) {
                    ImGui::OpenPopup("##note_editor");
                    state_.longPressOpened = openOnLongPress;
                }
                if (ImGui::BeginPopupContextItem("##note_editor")) {
                    if (!step.active) {
                        ImGui::TextDisabled("Activate this step to edit its note.");
                    } else {
                        ImGui::Text("%s, step %d", label.c_str(), i + 1);
                        ImGui::Separator();
                        bool noteEdited = false;

                        ImGui::TextUnformatted("Velocity");
                        const ImVec2 velocityStart = ImGui::GetCursorScreenPos();
                        const ImVec2 velocityEnd = ImVec2(
                            velocityStart.x + 230.0f * context.uiScale,
                            velocityStart.y + ImGui::GetFrameHeight());
                        const bool velocityDoubleClick = ImGui::IsMouseHoveringRect(velocityStart, velocityEnd) &&
                            ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left);
                        if (ImGui::IsMouseHoveringRect(velocityStart, velocityEnd) &&
                            ImGui::IsMouseClicked(ImGuiMouseButton_Left) && !velocityDoubleClick) {
                            state_.pendingSliderClick = InlineEditor::Velocity;
                            state_.pendingSliderNote = lane.note;
                            state_.pendingSliderStep = i;
                            state_.pendingVelocity = step.velocity;
                            state_.pendingSliderClickTime = ImGui::GetTime();
                        }
                        ImGui::SetNextItemWidth(230.0f * context.uiScale);
                        const bool velocityChanged = remidy_imgui::metalSliderFloat("##velocity_slider", &step.velocity,
                                                                         0.0f, 1.0f, "%.3f",
                                                                         ImGuiSliderFlags_NoInput);
                        const ImVec2 velocityMin = ImGui::GetItemRectMin();
                        const ImVec2 velocityMax = ImGui::GetItemRectMax();
                        if (velocityDoubleClick && state_.pendingSliderClick == InlineEditor::Velocity &&
                            state_.pendingSliderNote == lane.note && state_.pendingSliderStep == i) {
                            step.velocity = state_.pendingVelocity;
                            state_.inlineEditor = InlineEditor::Velocity;
                            state_.inlineEditorNote = lane.note;
                            state_.inlineEditorStep = i;
                            std::snprintf(state_.inlineEditorText.data(), state_.inlineEditorText.size(),
                                          "%.3f", step.velocity);
                            state_.focusInlineEditor = true;
                            state_.pendingSliderClick = InlineEditor::None;
                            noteEdited = true;
                        } else {
                            noteEdited |= velocityChanged;
                        }
                        step.velocity = std::clamp(step.velocity, 0.0f, 1.0f);
                        if (state_.inlineEditor == InlineEditor::Velocity &&
                            state_.inlineEditorNote == lane.note && state_.inlineEditorStep == i) {
                            ImGui::SetCursorScreenPos(velocityMin);
                            ImGui::SetNextItemWidth(velocityMax.x - velocityMin.x);
                            if (state_.focusInlineEditor) {
                                ImGui::SetKeyboardFocusHere();
                                state_.focusInlineEditor = false;
                            }
                            const bool commit = ImGui::InputText("##velocity_text", state_.inlineEditorText.data(),
                                                                 state_.inlineEditorText.size(),
                                                                 ImGuiInputTextFlags_EnterReturnsTrue |
                                                                 ImGuiInputTextFlags_AutoSelectAll);
                            const bool lostFocus = ImGui::IsItemDeactivated();
                            if (commit) {
                                char* end{};
                                const float value = std::strtof(state_.inlineEditorText.data(), &end);
                                if (end != state_.inlineEditorText.data()) {
                                    step.velocity = std::clamp(value, 0.0f, 1.0f);
                                    noteEdited = true;
                                }
                                state_.inlineEditor = InlineEditor::None;
                            } else if (ImGui::IsKeyPressed(ImGuiKey_Escape) || lostFocus) {
                                state_.inlineEditor = InlineEditor::None;
                            }
                        }

                        ImGui::TextUnformatted("Note attribute type");
                        uint8_t attributeType = step.attributeType;
                        ImGui::SetNextItemWidth(200.0f * context.uiScale);
                        if (ImGui::InputScalar("##attribute_type_input", ImGuiDataType_U8,
                                               &attributeType, nullptr, nullptr, "%u")) {
                            step.attributeType = std::min<uint8_t>(attributeType, 127);
                            noteEdited = true;
                        }
                        const ImVec2 attributeTypeMin = ImGui::GetItemRectMin();
                        const ImVec2 attributeTypeMax = ImGui::GetItemRectMax();
                        ImGui::SameLine();
                        if (ImGui::ArrowButton("##attribute_type_dropdown", ImGuiDir_Down))
                            ImGui::OpenPopup("##attribute_type_options");
                        ImGui::SetNextWindowPos(attributeTypeMin, ImGuiCond_Appearing);
                        ImGui::SetNextWindowSize(ImVec2(attributeTypeMax.x - attributeTypeMin.x, 0.0f),
                                                 ImGuiCond_Appearing);
                        if (ImGui::BeginPopup("##attribute_type_options")) {
                            if (ImGui::Selectable("Pitch 7.9 (3)", step.attributeType == 3)) {
                                step.attributeType = 3;
                                noteEdited = true;
                            }
                            ImGui::EndPopup();
                        }

                        ImGui::TextUnformatted("Note attribute value");
                        uint16_t attributeValue = step.attributeValue;
                        const uint16_t minAttributeValue = 0;
                        const uint16_t maxAttributeValue = 65535;
                        const ImVec2 attributeValueStart = ImGui::GetCursorScreenPos();
                        const ImVec2 attributeValueEnd = ImVec2(
                            attributeValueStart.x + 230.0f * context.uiScale,
                            attributeValueStart.y + ImGui::GetFrameHeight());
                        const bool attributeValueDoubleClick =
                            ImGui::IsMouseHoveringRect(attributeValueStart, attributeValueEnd) &&
                            ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left);
                        if (ImGui::IsMouseHoveringRect(attributeValueStart, attributeValueEnd) &&
                            ImGui::IsMouseClicked(ImGuiMouseButton_Left) && !attributeValueDoubleClick) {
                            state_.pendingSliderClick = InlineEditor::AttributeValue;
                            state_.pendingSliderNote = lane.note;
                            state_.pendingSliderStep = i;
                            state_.pendingAttributeValue = step.attributeValue;
                            state_.pendingSliderClickTime = ImGui::GetTime();
                        }
                        ImGui::SetNextItemWidth(230.0f * context.uiScale);
                        const bool attributeValueChanged = ImGui::SliderScalar(
                            "##attribute_value_slider", ImGuiDataType_U16, &attributeValue,
                            &minAttributeValue, &maxAttributeValue, "%u", ImGuiSliderFlags_NoInput);
                        const ImVec2 attributeValueMin = ImGui::GetItemRectMin();
                        const ImVec2 attributeValueMax = ImGui::GetItemRectMax();
                        if (attributeValueDoubleClick &&
                            state_.pendingSliderClick == InlineEditor::AttributeValue &&
                            state_.pendingSliderNote == lane.note && state_.pendingSliderStep == i) {
                            step.attributeValue = state_.pendingAttributeValue;
                            state_.inlineEditor = InlineEditor::AttributeValue;
                            state_.inlineEditorNote = lane.note;
                            state_.inlineEditorStep = i;
                            std::snprintf(state_.inlineEditorText.data(), state_.inlineEditorText.size(), "%u",
                                          static_cast<unsigned>(step.attributeValue));
                            state_.focusInlineEditor = true;
                            state_.pendingSliderClick = InlineEditor::None;
                            noteEdited = true;
                        } else {
                            step.attributeValue = attributeValue;
                            noteEdited |= attributeValueChanged;
                        }
                        if (state_.inlineEditor == InlineEditor::AttributeValue &&
                            state_.inlineEditorNote == lane.note && state_.inlineEditorStep == i) {
                            ImGui::SetCursorScreenPos(attributeValueMin);
                            ImGui::SetNextItemWidth(attributeValueMax.x - attributeValueMin.x);
                            if (state_.focusInlineEditor) {
                                ImGui::SetKeyboardFocusHere();
                                state_.focusInlineEditor = false;
                            }
                            const bool commit = ImGui::InputText("##attribute_value_text",
                                                                 state_.inlineEditorText.data(),
                                                                 state_.inlineEditorText.size(),
                                                                 ImGuiInputTextFlags_EnterReturnsTrue |
                                                                 ImGuiInputTextFlags_AutoSelectAll);
                            const bool lostFocus = ImGui::IsItemDeactivated();
                            if (commit) {
                                char* end{};
                                const unsigned long value = std::strtoul(state_.inlineEditorText.data(), &end, 10);
                                if (end != state_.inlineEditorText.data()) {
                                    step.attributeValue = static_cast<uint16_t>(std::min(value, 65535ul));
                                    noteEdited = true;
                                }
                                state_.inlineEditor = InlineEditor::None;
                            } else if (ImGui::IsKeyPressed(ImGuiKey_Escape) || lostFocus) {
                                state_.inlineEditor = InlineEditor::None;
                            }
                        }

                        if (state_.inlineEditor != InlineEditor::None &&
                            state_.inlineEditorNote == lane.note && state_.inlineEditorStep == i)
                            inlineEditorVisible = true;

                        if (noteEdited) {
                            state_.dirty = true;
                            editedThisFrame = true;
                        }
                    }
                    ImGui::EndPopup();
                }
                if (stepHovered)
                    ImGui::SetTooltip("%s | Step %d | velocity %.2f | gate %.0f%%\n"
                                      "Right-click to edit note attributes.", label.c_str(),
                                      i + 1, step.velocity, step.gate * 100.0f);
                ImGui::PopID();
                if (i + 1 < state_.patternSteps)
                    ImGui::SameLine();
            }
            ImGui::PopID();
        }
        if (playbackStep) {
            const float x = stepsOrigin.x + static_cast<float>(*playbackStep * stepWidth);
            drawPlayheadBar(ImGui::GetWindowDrawList(), x, stepsOrigin,
                            {stepsOrigin.x + state_.patternSteps * stepWidth, ImGui::GetCursorScreenPos().y},
                            context.uiScale);
        }
        if (state_.inlineEditor != InlineEditor::None && !inlineEditorVisible) {
            state_.inlineEditor = InlineEditor::None;
            state_.focusInlineEditor = false;
            state_.inlineEditorText.fill('\0');
        }
        ImGui::PopStyleVar();
        ImGui::EndChild();
        ImGui::BeginChild("##StepSequencerVelocity", ImVec2(0.0f, velocityPanelHeight), true,
                          ImGuiWindowFlags_HorizontalScrollbar);
        ImGui::TextDisabled("Velocity / automation");
        ImGui::SameLine();
        ImGui::TextDisabled("Each active note is shown separately; editing will be added in-place later.");
        const ImVec2 meterOrigin = ImGui::GetCursorScreenPos();
        const ImVec2 meterAvailable = ImGui::GetContentRegionAvail();
        const float meterWidth = std::max(meterAvailable.x, labelWidth + state_.patternSteps * stepWidth);
        const float meterHeight = std::max(20.0f * context.uiScale, meterAvailable.y - 2.0f * context.uiScale);
        auto* drawList = ImGui::GetWindowDrawList();
        const float meterLeft = meterOrigin.x + labelWidth;
        const float meterBottom = meterOrigin.y + meterHeight;
        drawList->AddLine(ImVec2(meterLeft, meterBottom), ImVec2(meterOrigin.x + meterWidth, meterBottom),
                          ImGui::GetColorU32(ImGuiCol_Border));
        for (int stepIndex = 0; stepIndex < state_.patternSteps; ++stepIndex) {
            const float x = meterLeft + stepIndex * stepWidth;
            drawList->AddLine(ImVec2(x, meterOrigin.y), ImVec2(x, meterBottom),
                              ImGui::GetColorU32(ImGuiCol_Separator));
            std::vector<const NoteLane*> activeLanes;
            for (const auto& lane : state_.lanes)
                if (lane.steps[static_cast<size_t>(stepIndex)].active)
                    activeLanes.push_back(&lane);
            for (size_t laneIndex = 0; laneIndex < activeLanes.size(); ++laneIndex) {
                const auto& lane = *activeLanes[laneIndex];
                const float barWidth = (stepWidth - 2.0f) / static_cast<float>(activeLanes.size());
                const float barHeight = lane.steps[static_cast<size_t>(stepIndex)].velocity * meterHeight;
                const float barLeft = x + 1.0f + laneIndex * barWidth;
                drawList->AddRectFilled(ImVec2(barLeft, meterBottom - barHeight),
                                        ImVec2(barLeft + std::max(1.0f, barWidth - 1.0f), meterBottom),
                                        ImGui::ColorConvertFloat4ToU32(noteColor(lane.note)));
            }
        }
        drawList->AddLine(ImVec2(meterLeft + state_.patternSteps * stepWidth, meterOrigin.y),
                          ImVec2(meterLeft + state_.patternSteps * stepWidth, meterBottom),
                          ImGui::GetColorU32(ImGuiCol_Separator));
        if (playbackStep) {
            const float x = meterLeft + static_cast<float>(*playbackStep * stepWidth);
            drawPlayheadBar(drawList, x, {meterLeft, meterOrigin.y},
                            {meterLeft + state_.patternSteps * stepWidth, meterBottom}, context.uiScale);
        }
        ImGui::Dummy(ImVec2(meterWidth, meterHeight));
        ImGui::EndChild();
        if (editedThisFrame && state_.dirty)
            apply(context);
        ImGui::TextDisabled("Changes apply immediately");
        ImGui::SameLine();
        if (remidy_imgui::metalButton("Reload"))
            resetFromPreview(false, true);
        if (!state_.status.empty()) {
            ImGui::SameLine();
            ImGui::TextDisabled("%s", state_.status.c_str());
        }
    }
    ImGui::End();
    state_.visible = open;
}

bool StepSequencerEditor::apply(const RenderContext& context) {
    if (state_.pendingOriginWarning || !context.applyEdits || !state_.preview || !state_.preview->rawMidiData)
        return false;

    const auto& raw = *state_.preview->rawMidiData;
    struct TimedWords { uint64_t tick{}; std::vector<uapmd_ump_t> words; int order{}; };
    std::vector<TimedWords> events;
    const auto metadata = readStepMetadata(raw);
    for (size_t i = 0; i < raw.umpEvents.size();) {
        umppi::Ump ump(raw.umpEvents[i]);
        const size_t wordCount = static_cast<size_t>(std::max(1, ump.getSizeInInts()));
        const size_t end = std::min(raw.umpEvents.size(), i + wordCount);
        const auto status = ump.getStatusCode();
        const bool isNote = (ump.getMessageType() == umppi::MessageType::MIDI1 ||
                             ump.getMessageType() == umppi::MessageType::MIDI2) &&
            (status == umppi::MidiChannelStatus::NOTE_ON ||
             status == umppi::MidiChannelStatus::NOTE_OFF);
        bool ownsNote = false;
        if (isNote) {
            const auto eventNote = ump.getMessageType() == umppi::MessageType::MIDI1
                ? ump.getMidi1Note() : ump.getMidi2Note();
            ownsNote = ump.getGroup() == state_.group &&
                       ump.getChannelInGroup() == state_.channel &&
                       std::any_of(state_.lanes.begin(), state_.lanes.end(), [eventNote](const auto& lane) {
                           return lane.note == eventNote;
                       });
        }
        const bool ownsMetadata = std::find(metadata.packet_indices.begin(),
            metadata.packet_indices.end(), i) != metadata.packet_indices.end();
        if (!ownsNote && !ownsMetadata)
            events.push_back({i < raw.tickTimestamps.size() ? raw.tickTimestamps[i] : 0,
                              {raw.umpEvents.begin() + static_cast<std::ptrdiff_t>(i),
                               raw.umpEvents.begin() + static_cast<std::ptrdiff_t>(end)}, 0});
        i = end;
    }

    const auto appendMarker = [&](std::string_view text, uint64_t tick) {
        TimedWords event{tick, {}, 0};
        for (const auto& ump : umppi::UmpFactory::flexDataText(
                state_.group, umppi::FlexDataAddress::CHANNEL_FIELD, state_.channel,
                umppi::FlexDataStatusBank::METADATA_TEXT, umppi::MetadataTextStatus::UNKNOWN,
                std::string(text)))
            event.words.insert(event.words.end(), {ump.int1, ump.int2, ump.int3, ump.int4});
        events.push_back(std::move(event));
    };
    appendMarker(gridMarker, stepTicks());
    const auto loopTicks = patternTicks();
    for (int repetition = 0; repetition < state_.repetitions; ++repetition) {
        const auto baseTick = loopTicks * static_cast<uint64_t>(repetition);
        appendMarker(loopMarker, baseTick + loopTicks);
        for (const auto& lane : state_.lanes) {
            for (size_t i = 0; i < lane.steps.size(); ++i) {
                const auto& step = lane.steps[i];
                if (!step.active)
                    continue;
                const auto onTick = baseTick + static_cast<uint64_t>(i) * stepTicks();
                const auto offTick = onTick + std::max<uint64_t>(1,
                    static_cast<uint64_t>(std::llround(step.gate * stepTicks())));
                const auto on = umppi::UmpFactory::midi2NoteOn(
                    state_.group, state_.channel, lane.note, step.attributeType,
                    static_cast<uint16_t>(std::llround(step.velocity * 65535.0f)), step.attributeValue);
                const auto off = umppi::UmpFactory::midi2NoteOff(
                    state_.group, state_.channel, lane.note, step.attributeType, 0, step.attributeValue);
                events.push_back({onTick, {static_cast<uapmd_ump_t>(on >> 32),
                                           static_cast<uapmd_ump_t>(on)}, 1});
                events.push_back({offTick, {static_cast<uapmd_ump_t>(off >> 32),
                                            static_cast<uapmd_ump_t>(off)}, -1});
            }
        }
    }

    std::stable_sort(events.begin(), events.end(), [](const auto& a, const auto& b) {
        if (a.tick != b.tick)
            return a.tick < b.tick;
        return a.order < b.order;
    });
    std::vector<uapmd_ump_t> newEvents;
    std::vector<uint64_t> newTicks;
    for (const auto& event : events) {
        newEvents.insert(newEvents.end(), event.words.begin(), event.words.end());
        newTicks.insert(newTicks.end(), event.words.size(), event.tick);
    }
    std::string error;
    if (!context.applyEdits(state_.trackIndex, state_.clipId, std::move(newEvents),
                            std::move(newTicks), error)) {
        state_.status = error.empty() ? "Apply failed" : error;
        return false;
    }
    state_.dirty = false;
    state_.status = "Applied";
    if (context.reloadPreview) {
        if (auto preview = context.reloadPreview(state_.trackIndex, state_.clipId))
            state_.preview = std::move(preview);
    }
    return true;
}

} // namespace uapmd_app_gui
