#include "SequenceEditor.hpp"

#include <algorithm>
#include <cmath>
#include <format>
#include <iostream>
#include <limits>
#include <map>
#include <unordered_map>
#include <unordered_set>

#include <imgui.h>
#include "SharedTheme.hpp"
#include <imgui_internal.h>
#include <ImTimeline.h>
#include "TrackLegendNodeView.hpp"
#include "TimelineLaneAssignment.hpp"

#include <uapmd-app-model/uapmd-app-model.hpp>
#include "ClipPreview.hpp"
#include "ContextActions.hpp"
#include "Playhead.hpp"

using namespace uapmd;

namespace uapmd_app_gui {

namespace {

constexpr int32_t kTimelineSectionId = 0;
constexpr float kTimelineSectionSpacing = 5.0f; // Matches Timeline::DrawTimeline spacing
constexpr float kTimelineFrameInset = 8.0f;      // Reserved by Timeline::DrawTimeline
constexpr float kTimelineSectionInset = 1.0f;   // Offset of the first section within the frame
constexpr ImU32 kLoopBandColor = IM_COL32(70, 150, 255, 150);
constexpr ImU32 kLoopEdgeColor = IM_COL32(120, 185, 255, 255);
constexpr ImU32 kLoopLaneTintColor = IM_COL32(70, 150, 255, 24);
constexpr ImU32 kLoopLaneEdgeColor = IM_COL32(120, 185, 255, 110);
constexpr ImU32 kLoopOffBandColor = IM_COL32(150, 150, 150, 90);
constexpr ImU32 kLoopOffEdgeColor = IM_COL32(170, 170, 170, 200);

ImVec4 withAlpha(const ImVec4& color, float alpha) {
    return ImVec4(color.x, color.y, color.z, alpha);
}

ImVec4 mixColor(const ImVec4& a, const ImVec4& b, float t) {
    return ImLerp(a, b, t);
}

uint64_t mixHash(uint64_t seed, uint64_t value) {
    constexpr uint64_t kPrime = 1099511628211ull;
    seed ^= value + 0x9e3779b97f4a7c15ull + (seed << 6) + (seed >> 2);
    seed *= kPrime;
    return seed;
}

uint64_t midiSourceFingerprint(const uapmd::MidiClipSourceNode& midiSource) {
    const auto& words = midiSource.umpEvents();
    const auto& ticks = midiSource.eventTimestampsTicks();
    uint64_t hash = 1469598103934665603ull;
    hash = mixHash(hash, words.size());
    hash = mixHash(hash, ticks.size());
    hash = mixHash(hash, static_cast<uint64_t>(midiSource.tickResolution()));
    hash = mixHash(hash, static_cast<uint64_t>(midiSource.clipTempo() * 1000.0));

    const size_t sampleCount = std::min<size_t>(words.size(), 24);
    for (size_t i = 0; i < sampleCount; ++i) {
        size_t index = (sampleCount <= 1 || words.size() <= 1)
            ? 0
            : (i * (words.size() - 1)) / (sampleCount - 1);
        hash = mixHash(hash, words[index]);
        if (index < ticks.size())
            hash = mixHash(hash, ticks[index]);
    }

    return hash;
}

uint64_t clipWarpFingerprint(const uapmd::ClipData& clipData) {
    uint64_t hash = 1469598103934665603ull;
    hash = mixHash(hash, clipData.markers.size());
    for (const auto& marker : clipData.markers) {
        const auto reference = marker.timeReference(clipData.referenceId, "master_track");
        hash = mixHash(hash, std::bit_cast<uint64_t>(marker.clipPositionOffset));
        hash = mixHash(hash, static_cast<uint64_t>(reference.type));
        for (unsigned char ch : reference.referenceId)
            hash = mixHash(hash, ch);
        for (unsigned char ch : marker.markerId)
            hash = mixHash(hash, ch);
        for (unsigned char ch : marker.name)
            hash = mixHash(hash, ch);
    }

    hash = mixHash(hash, clipData.audioWarps.size());
    for (const auto& warp : clipData.audioWarps) {
        const auto reference = warp.timeReference(clipData.referenceId, "master_track");
        hash = mixHash(hash, std::bit_cast<uint64_t>(warp.clipPositionOffset));
        hash = mixHash(hash, std::bit_cast<uint64_t>(warp.speedRatio));
        hash = mixHash(hash, static_cast<uint64_t>(reference.type));
        for (unsigned char ch : reference.referenceId)
            hash = mixHash(hash, ch);
    }
    return hash;
}

bool timelineStyleMatches(const ImTimelineStyle& style, const SequenceEditor::RenderContext& context) {
    const int expectedHeaderHeight = static_cast<int>(24.0f * context.uiScale);
    const int expectedScrollbarThickness = static_cast<int>(12.0f * context.uiScale);
    const float expectedSeekbarWidth = 2.0f * context.uiScale;
    return std::fabs(style.LegendWidth - context.legendWidth) < 0.5f &&
        style.HeaderHeight == expectedHeaderHeight &&
        style.ScrollbarThickness == expectedScrollbarThickness &&
        std::fabs(style.SeekbarWidth - expectedSeekbarWidth) < 0.5f;
}

int32_t currentPlayheadFrame(uapmd_app::AppModel& appModel, const TimelineAxis& axis) {
    const int32_t sampleRate = appModel.sampleRate();
    if (sampleRate <= 0)
        return -1;
    const auto sample = appModel.sequencer().engine()->playbackPosition();
    return sample >= 0 ? axis.frameFromSeconds(static_cast<double>(sample) / sampleRate) : -1;
}
} // namespace

SequenceEditor::~SequenceEditor() = default;

void SequenceEditor::setAxisMode(TimelineAxisMode mode) {
    if (axis_.mode() == mode)
        return;
    axis_.setMode(mode);
    // Every cached frame extent -- the clip rows, the timeline's own nodes, the current zoom --
    // was computed under the outgoing mapping, so none of it survives the switch. Dropping the
    // explicit zoom lets the rebuild pick the new axis's default rather than reinterpreting a
    // pixels-per-millisecond value as pixels-per-tick.
    timeline_.hasExplicitZoom = false;
    timeline_.hasPendingFit = false;
    timeline_.dirty = true;
}

void SequenceEditor::renderSnapCombo(const RenderContext& context) {
    // Wide enough for the longest label, so the navigator beside it keeps its room.
    ImGui::SetNextItemWidth(ImGui::CalcTextSize("Free").x + ImGui::GetFrameHeight() +
                            ImGui::GetStyle().FramePadding.x * 2.0f + 4.0f * context.uiScale);
    remidy_imgui::metalCombo("##timeline_snap", &snapIndex_, kSnapLabels, kSnapOptionCount);
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("Snap for moving and resizing clips and the loop region. Hold Alt while dragging to place freely.");
}

void SequenceEditor::renderFollowPlayheadButton() {
    const bool following = follow_playhead_;
    const float size = ImGui::GetFrameHeight();
    if (following)
        ImGui::PushStyleColor(ImGuiCol_Button, ImGui::GetStyleColorVec4(ImGuiCol_ButtonActive));
    if (remidy_imgui::metalButton("##FollowPlayhead", ImVec2(size, size)))
        follow_playhead_ = !following;
    if (following)
        ImGui::PopStyleColor();
    if (!ImGui::IsItemVisible())
        return;

    const ImVec2 center = (ImGui::GetItemRectMin() + ImGui::GetItemRectMax()) * 0.5f;
    const float scale = size / 24.0f;
    const auto at = [&](float x, float y) { return center + ImVec2(x, y) * scale; };
    const ImU32 color = follow_playhead_ ? ImGui::GetColorU32(kPlayheadColor)
        : ImGui::GetColorU32(remidy_imgui::metalTheme().light_text);
    const float stroke = 1.75f * scale;
    auto* drawList = ImGui::GetWindowDrawList();
    // Match the ruler's playhead marker, with an arrow pointing toward it.
    drawList->AddTriangleFilled(at(2.0f, -7.0f), at(8.0f, -7.0f), at(5.0f, -3.0f), color);
    drawList->AddLine(at(5.0f, -4.0f), at(5.0f, 7.0f), color, stroke);
    drawList->AddLine(at(-8.0f, 1.0f), at(1.0f, 1.0f), color, stroke);
    drawList->AddLine(at(-2.0f, -2.0f), at(1.0f, 1.0f), color, stroke);
    drawList->AddLine(at(-2.0f, 4.0f), at(1.0f, 1.0f), color, stroke);

    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("Follow playhead (%s)\nAuto-page the timeline during playback", follow_playhead_ ? "on" : "off");
}

double SequenceEditor::snapToGrid(double seconds) const {
    if (ImGui::GetIO().KeyAlt)
        return seconds;
    return std::max(0.0, axis_.snapSeconds(
        seconds, kSnapValues[std::clamp(snapIndex_, 0, kSnapOptionCount - 1)]));
}

bool SequenceEditor::renderClipGrips(const RenderContext& context,
                                     const std::vector<TimelineClipHitBox>& boxes,
                                     ImVec2 areaMin, ImVec2 areaMax, bool acceptsInput) {
    const float gripWidth = 14.0f * context.uiScale;
    std::vector<ClipSpan> spans;
    spans.reserve(boxes.size());
    for (const auto& box : boxes)
        spans.push_back({box.target.track_index, box.target.clip_id,
                         box.visual_min.y, box.visual_min.x, box.visual_max.x});
    const auto grips = layoutClipGrips(spans, gripWidth);
    auto boxOf = [&](int32_t trackIndex, int32_t clipId) -> const TimelineClipHitBox* {
        for (const auto& box : boxes)
            if (box.target.track_index == trackIndex && box.target.clip_id == clipId)
                return &box;
        return nullptr;
    };

    // The grip under a point, and whether the point is in its upper (resize) half. Where a
    // short clip's grips overlap, the one whose edge is nearer wins.
    struct Hit { const ClipGrip* grip; bool upperHalf; };
    auto hitAt = [&](ImVec2 p) -> std::optional<Hit> {
        std::optional<Hit> best;
        for (const auto& grip : grips) {
            const auto* box = boxOf(grip.trackIndex, grip.clipId);
            if (!box || p.x < grip.left || p.x > grip.right || p.y < box->visual_min.y || p.y > box->visual_max.y)
                continue;
            if (!best || std::abs(grip.edgeX - p.x) < std::abs(best->grip->edgeX - p.x))
                best = Hit{&grip, p.y < (box->visual_min.y + box->visual_max.y) * 0.5f};
        }
        return best;
    };

    auto* draw = timelineSelectionDrawList();
    draw->PushClipRect(areaMin, areaMax, true);
    auto& drag = timeline_.gripDrag;

    // Each grip is a tab split across the middle: a resize mark in its upper half and a move
    // mark in its lower half, so which half does what is visible before anything is dragged.
    // Translucent, as uapmd-cmp's: the grips mark the clip's ends without blotting out the lane.
    const ImU32 fill = ImGui::GetColorU32(ImGuiCol_ButtonHovered, 0.45f);
    const ImU32 fillActive = ImGui::GetColorU32(ImGuiCol_ButtonActive, 0.7f);
    const ImU32 mark = ImGui::GetColorU32(ImGuiCol_Text, 0.8f);
    for (const auto& grip : grips) {
        const auto* box = boxOf(grip.trackIndex, grip.clipId);
        if (!box)
            continue;
        const bool active = drag.active && drag.trackIndex == grip.trackIndex && drag.clipId == grip.clipId;
        const float top = box->visual_min.y, bottom = box->visual_max.y, mid = (top + bottom) * 0.5f;
        draw->AddRectFilled({grip.left, top}, {grip.right, bottom}, active ? fillActive : fill);
        draw->AddLine({grip.left, mid}, {grip.right, mid}, mark);
        const float cx = (grip.left + grip.right) * 0.5f;
        const float unit = std::max(1.0f, (grip.right - grip.left) / 6.0f);
        const float upperMid = top + (bottom - top) * 0.25f;
        const float barHalf = std::min((bottom - top) / 8.0f, unit * 3.0f);
        draw->AddLine({cx - unit, upperMid - barHalf}, {cx - unit, upperMid + barHalf}, mark, 1.5f);
        draw->AddLine({cx + unit, upperMid - barHalf}, {cx + unit, upperMid + barHalf}, mark, 1.5f);
        const float lowerMid = top + (bottom - top) * 0.75f;
        for (int row = -1; row <= 1; ++row)
            for (int col : {-1, 1})
                draw->AddCircleFilled({cx + col * unit, lowerMid + row * unit * 1.6f}, unit * 0.6f, mark);
    }

    const ImVec2 mouse = ImGui::GetMousePos();
    auto& appModel = uapmd_app::AppModel::instance();
    const double sampleRate = std::max(1.0, static_cast<double>(appModel.sampleRate()));
    bool owns = drag.active;
    if (!drag.active && acceptsInput) {
        if (const auto hit = hitAt(mouse)) {
            ImGui::SetMouseCursor(hit->upperHalf ? ImGuiMouseCursor_ResizeEW : ImGuiMouseCursor_ResizeAll);
            if (ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
                const auto tracks = appModel.getTimelineTracks();
                const auto trackIndex = hit->grip->trackIndex;
                const auto* clip = trackIndex >= 0 && trackIndex < static_cast<int32_t>(tracks.size()) && tracks[trackIndex]
                    ? tracks[trackIndex]->clipManager().getClip(hit->grip->clipId) : nullptr;
                if (clip) {
                    const double start = static_cast<double>(clip->position.samples) / sampleRate;
                    const double end = static_cast<double>(clip->position.samples + clip->durationSamples) / sampleRate;
                    drag = {};
                    drag.active = true;
                    drag.trackIndex = trackIndex;
                    drag.clipId = hit->grip->clipId;
                    drag.action = gripAction(hit->grip->edge, hit->upperHalf);
                    drag.pressX = mouse.x;
                    drag.original = {start, end};
                    // A MIDI clip's content shifts along past its start; audio has nothing there.
                    drag.earliestStart = clip->clipType == uapmd::ClipType::Midi
                        ? 0.0 : start - static_cast<double>(clip->sourceOffsetSamples) / sampleRate;
                    drag.minLength = 1.0 / sampleRate;
                    owns = true;
                    // A press on a grip selects its clip, as a press on the clip would.
                    auto& actions = context.clipActions;
                    if (actions.isSelected && actions.select && !actions.isSelected(trackIndex, drag.clipId))
                        actions.select({{trackIndex, drag.clipId}}, false, false);
                }
            }
        }
    }

    if (drag.active) {
        ImGui::SetMouseCursor(drag.action == GripAction::Move ? ImGuiMouseCursor_ResizeAll : ImGuiMouseCursor_ResizeEW);
        const float scale = timeline_.widget->GetScale();
        const float dx = mouse.x - drag.pressX;
        const bool pastDeadZone = std::abs(dx) >= 4.0f * context.uiScale;
        const double editedEdge = drag.action == GripAction::ResizeEnd ? drag.original.end : drag.original.start;
        const double draggedEdge = scale > 0.0f
            ? axis_.secondsFromFrame(static_cast<double>(axis_.frameFromSeconds(editedEdge)) + dx / scale)
            : editedEdge;
        const auto proposal = proposeClipEdit(drag.action, drag.original, drag.earliestStart, draggedEdge,
            [this](double seconds) { return snapToGrid(seconds); }, drag.minLength);

        const auto* box = boxOf(drag.trackIndex, drag.clipId);
        if (pastDeadZone && box && scale > 0.0f) {
            // Where the clip was, and where it is going.
            const double originFrame = axis_.frameFromSeconds(drag.original.start);
            auto xOf = [&](double seconds) {
                return box->visual_min.x +
                    static_cast<float>(static_cast<double>(axis_.frameFromSeconds(seconds)) - originFrame) * scale;
            };
            const float x1 = xOf(proposal.start), x2 = std::max(xOf(proposal.end), x1 + 2.0f);
            draw->AddRect(box->visual_min, box->visual_max, ImGui::GetColorU32(ImGuiCol_Text, 0.4f));
            draw->AddRectFilled({x1, box->visual_min.y}, {x2, box->visual_max.y}, ImGui::GetColorU32(ImGuiCol_HeaderActive, 0.3f));
            draw->AddRect({x1, box->visual_min.y}, {x2, box->visual_max.y},
                          ImGui::GetColorU32(ImGuiCol_PlotLinesHovered), 0.0f, 2.0f * context.uiScale);
            const double edge = drag.action == GripAction::ResizeEnd ? proposal.end : proposal.start;
            const float edgeX = drag.action == GripAction::ResizeEnd ? x2 : x1;
            draw->AddText({edgeX + 3.0f * context.uiScale, box->visual_min.y},
                          ImGui::GetColorU32(ImGuiCol_Text),
                          std::format("{:.2f} {}", axis_.unitsFromSeconds(edge), axis_.unitsLabel()).c_str());
        }

        if (ImGui::IsKeyPressed(ImGuiKey_Escape)) {
            drag = {};
        } else if (!ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
            const auto trackIndex = drag.trackIndex, clipId = drag.clipId;
            if (pastDeadZone && !(proposal == drag.original)) {
                switch (drag.action) {
                    case GripAction::Move:
                        if (context.moveClipAbsolute)
                            context.moveClipAbsolute(trackIndex, clipId, proposal.start);
                        break;
                    case GripAction::ResizeEnd:
                        if (context.resizeClip)
                            context.resizeClip(trackIndex, clipId, std::max<int64_t>(1,
                                std::llround((proposal.end - proposal.start) * sampleRate)));
                        break;
                    case GripAction::ResizeStart:
                        if (context.trimClipStart)
                            context.trimClipStart(trackIndex, clipId,
                                std::llround((proposal.start - drag.original.start) * sampleRate));
                        break;
                }
            }
            drag = {};
        }
    }
    draw->PopClipRect();
    return owns;
}

void SequenceEditor::showWindow(int32_t trackIndex) {
    auto [it, inserted] = windows_.try_emplace(trackIndex);
    it->second.visible = true;
    if (inserted)
        timeline_.dirty = true;
}

void SequenceEditor::hideWindow(int32_t trackIndex) {
    auto it = windows_.find(trackIndex);
    if (it != windows_.end()) {
        it->second.visible = false;
    }
}

bool SequenceEditor::isVisible(int32_t trackIndex) const {
    auto it = windows_.find(trackIndex);
    return it != windows_.end() && it->second.visible;
}

void SequenceEditor::refreshClips(int32_t trackIndex, const std::vector<ClipRow>& clips) {
    auto& state = windows_[trackIndex];
    state.displayClips = clips;
    timeline_.dirty = true;
    pruneClipPreviewCache(state);
}

void SequenceEditor::removeStaleWindows(int32_t maxValidTrackIndex) {
    bool removed = false;
    for (auto it = windows_.begin(); it != windows_.end();) {
        if (it->first > maxValidTrackIndex) {
            it = windows_.erase(it);
            removed = true;
        } else {
            ++it;
        }
    }
    if (removed)
        timeline_.dirty = true;
}

void SequenceEditor::invalidateTimeline() {
    timeline_.dirty = true;
}

void SequenceEditor::reset() {
    windows_.clear();
    // Undo and redo arrive here as a Cleared track-layout change, as does removing a track:
    // all three edit the project the user is already looking at, so the zoom is theirs and has
    // to survive. It is carried as a plain value because this drops the Timeline object the
    // rebuild would otherwise read it back from. Opening a project instead sets its view
    // explicitly, through MainWindow's projectLoaded hook.
    const bool keepZoom = timeline_.hasExplicitZoom && timeline_.widget;
    const float keptScale = keepZoom ? timeline_.widget->GetScale() : -1.0f;
    timeline_ = TimelineState{};
    timeline_.hasExplicitZoom = keepZoom;
    timeline_.keptScale = keptScale;
}

void SequenceEditor::render(const RenderContext& context) {
    // Collect track indices to avoid iterator invalidation
    std::vector<int32_t> trackIndices;
    trackIndices.reserve(windows_.size());
    for (const auto& entry : windows_) {
        trackIndices.push_back(entry.first);
    }

    for (int32_t trackIndex : trackIndices) {
        auto it = windows_.find(trackIndex);
        if (it == windows_.end()) {
            continue;
        }

        auto& state = it->second;
        if (!state.visible) {
            continue;
        }

        renderWindow(trackIndex, state, context);
    }
}

TrackProperties SequenceEditor::trackProperties(int32_t trackIndex, const RenderContext& context) const {
    if (context.document)
        if (auto id = context.document->addresses().trackReferenceId(trackIndex))
            if (auto track = context.document->view().getTrack(*id))
                return track->properties;
    TrackProperties properties;
    properties.order = trackIndex;
    return properties;
}

std::vector<int32_t> SequenceEditor::sortedTrackIndices(const RenderContext& context) const {
    std::vector<int32_t> indices;
    std::map<int32_t, TrackProperties> properties;
    for (const auto& [index, _] : windows_) {
        indices.push_back(index);
        properties.emplace(index, trackProperties(index, context));
    }
    std::sort(indices.begin(), indices.end(), [&](int32_t lhs, int32_t rhs) {
        if (lhs == kMasterTrackIndex || rhs == kMasterTrackIndex)
            return lhs < rhs;
        const auto& a = properties.at(lhs);
        const auto& b = properties.at(rhs);
        if (a.path == b.path && a.order == b.order)
            return lhs < rhs;
        return trackPresentationLess(a, b);
    });
    return indices;
}

void SequenceEditor::renderTrackProperties(int32_t trackIndex, SequenceEditorState& state,
                                         const RenderContext& context) {
    if (!context.document)
        return;
    auto properties = trackProperties(trackIndex, context);
    const auto apply = [&] {
        if (context.document->commands().setTrackProperties(trackIndex, properties))
            invalidateTimeline();
    };

    ImGui::SeparatorText("Track Properties");
    const auto rgb = properties.color;
    const ImVec4 color = rgb
        ? ImVec4((*rgb >> 16) / 255.0f, ((*rgb >> 8) & 0xFF) / 255.0f, (*rgb & 0xFF) / 255.0f, 1.0f)
        : ImGui::GetStyleColorVec4(ImGuiCol_Header);
    if (ImGui::ColorButton("##TrackColor", color, ImGuiColorEditFlags_NoAlpha)) {
        state.colorDraft = color;
        ImGui::OpenPopup("Track Color");
    }
    ImGui::SameLine();
    ImGui::TextUnformatted("Color");
    ImGui::SameLine();
    ImGui::BeginDisabled(!properties.color);
    if (remidy_imgui::metalButton("Reset to Default")) {
        properties.color.reset();
        apply();
    }
    ImGui::EndDisabled();
    if (ImGui::BeginPopup("Track Color")) {
        ImGui::ColorPicker3("##Picker", &state.colorDraft.x, ImGuiColorEditFlags_DisplayHex);
        if (remidy_imgui::metalButton("Apply")) {
            const auto channel = [](float value) {
                return static_cast<uint32_t>(std::lround(std::clamp(value, 0.0f, 1.0f) * 255.0f));
            };
            properties.color = (channel(state.colorDraft.x) << 16)
                | (channel(state.colorDraft.y) << 8) | channel(state.colorDraft.z);
            apply();
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (remidy_imgui::metalButton("Cancel"))
            ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }

    if (remidy_imgui::metalButton("Edit Path...")) {
        state.pathDraft.assign(std::max<size_t>(256, properties.path.size() + 1), '\0');
        std::copy(properties.path.begin(), properties.path.end(), state.pathDraft.begin());
        ImGui::OpenPopup("Track Path");
    }
    ImGui::SameLine();
    ImGui::TextUnformatted(properties.path.empty() ? "(no path)" : properties.path.c_str());
    if (ImGui::BeginPopupModal("Track Path", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::TextUnformatted("Organizational path (for example, Orchestra/Strings)");
        ImGui::TextDisabled("Case-sensitive; non-empty paths sort first.");
        ImGui::SetNextItemWidth(350.0f * context.uiScale);
        if (ImGui::IsWindowAppearing())
            ImGui::SetKeyboardFocusHere();
        const bool enter = ImGui::InputText("##Path", state.pathDraft.data(), state.pathDraft.size(),
            ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_CallbackResize,
            [](ImGuiInputTextCallbackData* data) {
                auto& buffer = *static_cast<std::vector<char>*>(data->UserData);
                buffer.resize(static_cast<size_t>(data->BufSize));
                data->Buf = buffer.data();
                return 0;
            }, &state.pathDraft);
        if (remidy_imgui::metalButton("Apply") || enter) {
            properties.path = state.pathDraft.data();
            apply();
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (remidy_imgui::metalButton("Cancel"))
            ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }

    // The master track stays first, regardless of organizational metadata.
    if (trackIndex == kMasterTrackIndex)
        return;
    if (!state.editingOrder) {
        state.orderDraft = properties.order;
        state.orderMin = std::min(0.0, properties.order);
        state.orderMax = std::max(1.0, properties.order);
        for (const auto& id : context.document->view().trackIds())
            if (const auto track = context.document->view().getTrack(id);
                track && track->properties.path == properties.path) {
                state.orderMin = std::min(state.orderMin, track->properties.order);
                state.orderMax = std::max(state.orderMax, track->properties.order);
            }
        state.orderMin -= 1.0;
        state.orderMax += 1.0;
        // ImGui requires double slider bounds within half the numeric range.
        constexpr double sliderLimit = std::numeric_limits<double>::max() / 4.0;
        state.orderMin = std::max(state.orderMin, -sliderLimit);
        state.orderMax = std::min(state.orderMax, sliderLimit);
    }
    ImGui::SetNextItemWidth(std::max(100.0f, ImGui::GetContentRegionAvail().x - 180.0f * context.uiScale));
    ImGui::SliderScalar("##TrackOrder", ImGuiDataType_Double, &state.orderDraft,
                       &state.orderMin, &state.orderMax, "%.3f");
    bool active = ImGui::IsItemActive();
    bool commit = ImGui::IsItemDeactivatedAfterEdit();
    ImGui::SameLine();
    ImGui::SetNextItemWidth(110.0f * context.uiScale);
    ImGui::InputDouble("Order", &state.orderDraft, 0.0, 0.0, "%.6g");
    active |= ImGui::IsItemActive();
    commit |= ImGui::IsItemDeactivatedAfterEdit();
    state.editingOrder = active;
    if (commit && std::isfinite(state.orderDraft)) {
        properties.order = state.orderDraft;
        apply();
    }
}

void SequenceEditor::renderWindow(int32_t trackIndex, SequenceEditorState& state, const RenderContext& context) {
    std::string windowTitle = trackIndex == uapmd::kMasterTrackIndex
        ? std::format("Track Details - Master Track###SequenceEditor{}", trackIndex)
        : std::format("Track Details - Track {}###SequenceEditor{}", trackIndex + 1, trackIndex);

    bool windowOpen = state.visible;
    std::string windowSizeId = std::format("SequenceEditorWindow{}", trackIndex);
    float baseWidth = 600.0f;
    const float viewportWidth = ImGui::GetIO().DisplaySize.x;
    if (viewportWidth > 0.0f && context.uiScale > 0.0f) {
        baseWidth = std::min(baseWidth, viewportWidth / context.uiScale);
    }

    if (context.setNextChildWindowSize) {
        context.setNextChildWindowSize(windowSizeId, ImVec2(baseWidth * context.uiScale, 480.0f * context.uiScale));
    }

    ImGui::SetNextWindowSizeConstraints(
        ImVec2(400.0f * context.uiScale, 300.0f * context.uiScale),
        ImVec2(FLT_MAX, FLT_MAX)
    );

    if (ImGui::Begin(windowTitle.c_str(), &windowOpen, ImGuiWindowFlags_None)) {
        if (context.updateChildWindowSizeState) {
            context.updateChildWindowSizeState(windowSizeId);
        }

        renderTrackProperties(trackIndex, state, context);
        ImGui::SeparatorText("Clips");
        float clipRegionHeight = ImGui::GetContentRegionAvail().y - ImGui::GetFrameHeightWithSpacing() * 2.0f;
        clipRegionHeight = std::max(60.0f * context.uiScale, clipRegionHeight);
        renderClipTable(trackIndex, state, context, clipRegionHeight);

        ImGui::Spacing();
        ImGui::Separator();
        ImGui::Spacing();

        // Action buttons
        if (trackIndex >= 0) {
            if (remidy_imgui::metalButton("Add an Empty MIDI2 Clip")) {
                if (context.addBlankMidiClipAtPosition)
                    context.addBlankMidiClipAtPosition(trackIndex, 0.0);
            }

            ImGui::SameLine();

            if (contextActionButton("Clear All")) {
                if (!state.displayClips.empty()) {
                    ImGui::OpenPopup("Clear All Clips?");
                }
            }

            if (ImGui::BeginPopupModal("Clear All Clips?", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
                ImGui::Text("This will remove all clips from this track.");
                ImGui::Text("Are you sure?");
                ImGui::Spacing();

                if (remidy_imgui::metalButton("Yes, Clear All", ImVec2(120 * context.uiScale, 0))) {
                    if (context.clearAllClips) {
                        context.clearAllClips(trackIndex);
                    }
                    ImGui::CloseCurrentPopup();
                }

                ImGui::SameLine();

                if (remidy_imgui::metalButton("Cancel", ImVec2(120 * context.uiScale, 0))) {
                    ImGui::CloseCurrentPopup();
                }

                ImGui::EndPopup();
            }
        } else {
            ImGui::TextDisabled("Master track editing is not available.");
        }
    }
    ImGui::End();

    if (!windowOpen) {
        state.visible = false;
    }
}

void SequenceEditor::renderClipTable(int32_t trackIndex, SequenceEditorState& state, const RenderContext& context, float availableHeight) {
    if (availableHeight <= 0.0f) {
        availableHeight = ImGui::GetContentRegionAvail().y;
    }
    availableHeight = std::max(availableHeight, 0.0f);

    std::string childId = std::format("##ClipTableRegion{}", trackIndex);
    if (ImGui::BeginChild(childId.c_str(), ImVec2(0, availableHeight), false, ImGuiWindowFlags_None)) {
        ImGuiTableFlags flags = ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_Resizable | ImGuiTableFlags_ScrollY;

        if (ImGui::BeginTable("ClipTable", 6, flags)) {
            ImGui::TableSetupColumn("Anchor",  ImGuiTableColumnFlags_WidthFixed, 120.0f * context.uiScale);
            ImGui::TableSetupColumn("Origin",  ImGuiTableColumnFlags_WidthFixed, 100.0f * context.uiScale);
            ImGui::TableSetupColumn("Position",  ImGuiTableColumnFlags_WidthFixed, 70.0f * context.uiScale);
            ImGui::TableSetupColumn("Name",  ImGuiTableColumnFlags_WidthStretch);
            ImGui::TableSetupColumn("Filename",  ImGuiTableColumnFlags_WidthStretch);
            ImGui::TableSetupColumn("Delete", ImGuiTableColumnFlags_WidthFixed, 70.0f * context.uiScale);
            ImGui::TableSetupScrollFreeze(0, 1);
            ImGui::TableHeadersRow();

            for (const auto& clip : state.displayClips) {
                renderClipRow(trackIndex, clip, context);
            }

            ImGui::EndTable();
        }
    }
    ImGui::EndChild();
}

void SequenceEditor::rebuildTimelineIfNeeded(const RenderContext& context) {
    const float laneHeight = std::ceil(std::max({80.0f * context.uiScale, 40.0f, context.legendHeight}));
    if (timeline_.widget && (laneHeight != timeline_.laneHeight || !timelineStyleMatches(timeline_.style, context)))
        timeline_.dirty = true;
    if (timeline_.dirty)
        rebuildTimeline(context, laneHeight);
}

void SequenceEditor::renderNavigator(const RenderContext& context, float barStartScreenX) {
    // The navigator lives outside the track scroll area and can render before the timeline.
    rebuildTimelineIfNeeded(context);
    if (!timeline_.widget)
        return;

    auto& appModel = uapmd_app::AppModel::instance();
    const auto bounds = appModel.timelineContentBounds();
    // The scrollable domain has to include the same trailing pad rebuildTimeline gives
    // the timeline's max frame. Without it the furthest scroll position puts the last clip's end
    // exactly on the right edge, so its end is clipped away and can never be brought into view.
    // (Deliberately not timeline->GetMaxFrame(): ImTimeline inflates that when zoomed out past
    // the content and never shrinks it back, which would permanently squash the region rect.)
    //
    // endSeconds rather than durationSeconds: this is an absolute position on a [0, domain] axis,
    // and the two only coincide when the first clip starts at zero.
    const double contentFrames = bounds.hasContent
        ? static_cast<double>(axis_.frameFromSeconds(bounds.endSeconds)) +
              static_cast<double>(axis_.trailingPadFrames())
        : 0.0;
    const int32_t playheadFrame = currentPlayheadFrame(appModel, axis_);

    // Overview lanes share the timeline's presentation order.
    const auto sortedTracks = sortedTrackIndices(context);
    std::vector<NavigatorClip> overview;
    for (size_t row = 0; row < sortedTracks.size(); ++row)
        for (const auto& clip : windows_[sortedTracks[row]].displayClips)
            overview.push_back({static_cast<int>(row),
                                static_cast<double>(clip.timelineStart),
                                static_cast<double>(clip.timelineEnd)});

    std::optional<NavigatorRenderProgress> freezeProgress;
    auto& frozenTrackManager =
        appModel.sequencer().engine()->frozenTrackManager();
    for (const auto trackIndex : sortedTracks)
        if (const auto progress =
                frozenTrackManager.renderProgressForTrack(trackIndex)) {
            freezeProgress = NavigatorRenderProgress{
                .trackNumber = trackIndex + 1,
                .progress = progress->progress,
                .renderedSeconds = progress->renderedSeconds,
                .totalSeconds = progress->totalSeconds,
            };
            break;
        }

    renderTimelineNavigator(*timeline_.widget, timeline_.hasExplicitZoom, axis_,
                            context.uiScale, barStartScreenX,
                            contentFrames, playheadFrame, timeline_.lastVisibleWidthPixels,
                            overview, static_cast<int>(sortedTracks.size()),
                            freezeProgress);
}

void SequenceEditor::pageToPlayhead(int32_t playheadFrame) {
    auto& widget = *timeline_.widget;
    const float scale = widget.GetScale();
    if (playheadFrame < 0 || scale <= 0.0f)
        return;

    constexpr double maxFrame = std::numeric_limits<int32_t>::max();
    const double pageWidth = std::floor(timeline_.lastVisibleWidthPixels / scale);
    const double start = widget.GetStartTimestamp();
    if (pageWidth < 1.0 || pageWidth >= maxFrame ||
        (playheadFrame >= start && playheadFrame < start + pageWidth))
        return;

    const double page = std::floor((playheadFrame - start) / pageWidth);
    const double pageStart = std::clamp(start + page * pageWidth, 0.0, maxFrame - pageWidth);
    // Leave room for a full page when playback continues past the current end.
    const auto pageEnd = static_cast<int32_t>(pageStart + pageWidth);
    if (pageEnd > widget.GetMaxFrame())
        widget.SetMaxFrame(pageEnd);
    widget.SetStartTimestamp(static_cast<int32_t>(pageStart));
}

void SequenceEditor::renderTimeline(const RenderContext& context) {
    rebuildTimelineIfNeeded(context);
    if (!timeline_.widget) {
        ImGui::TextUnformatted("Unable to build timeline.");
        return;
    }

    // ImTimeline starts its framed child after the ruler item and uses FramePadding as
    // window padding. Include both edges so the sections fit without an inner scrollbar.
    const auto& style = ImGui::GetStyle();
    const float contentHeight = timeline_.style.HeaderHeight + timeline_.sectionsHeight
        + kTimelineSectionInset + 2.0f * style.FramePadding.y
        + std::max(kTimelineFrameInset, style.ItemSpacing.y);
    const float timelineHeight = std::ceil(std::max(contentHeight, 120.0f * context.uiScale));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
    if (ImGui::BeginChild("##Timeline", ImVec2(0, timelineHeight), true,
                          ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse)) {
        const bool timelineHovered = ImGui::IsWindowHovered(ImGuiHoveredFlags_ChildWindows);
        const ImVec2 winPos = ImGui::GetWindowPos();
        const ImVec2 winSize = ImGui::GetWindowSize();
        const float clipAreaMinX = winPos.x + timeline_.style.LegendWidth;
        const float clipAreaMinY = winPos.y + static_cast<float>(timeline_.style.HeaderHeight);
        const float clipAreaMaxX = winPos.x + winSize.x;
        const float clipAreaMaxY = winPos.y + winSize.y;
        timeline_.lastVisibleWidthPixels = std::max(0.0f, ImGui::GetContentRegionAvail().x - timeline_.style.LegendWidth);
        if (timeline_.hasPendingFit && timeline_.lastVisibleWidthPixels > 0.0f) {
            timeline_.hasPendingFit = false;
            fitToSpan(timeline_.pendingFitSpanSeconds, timeline_.lastVisibleWidthPixels);
        }

        const bool popupBlocking = ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel);
        ImGuiIO& io = ImGui::GetIO();
        const bool anyMouseActivity = io.MouseDown[0] || io.MouseDown[1] ||
                                      io.MouseWheel != 0.0f || io.MouseWheelH != 0.0f;
        // Don't block input while the scrollbar is being dragged or while an ImGui item owned
        // by this timeline window is active (e.g. the legend volume slider): straying outside
        // the window mid-drag would zero io.MouseDown[0], causing the active widget to think
        // the mouse was released. The exemption must NOT apply to items active in other windows
        // (e.g. an overlay window being dragged above the timeline), or ImTimeline would see
        // the drag and move the underlying track. Scoped only to the "mouse outside window"
        // branch so that popup-blocking is always honoured regardless of active items.
        const bool scrollbarDragging = timeline_.widget->GetLastInputData().IsMovingScrollBar;
        const ImGuiWindow* timelineWindow = ImGui::GetCurrentWindow();
        bool timelineItemActive = false;
        if (ImGuiContext* ctx = ImGui::GetCurrentContext(); ctx->ActiveId != 0)
            for (const ImGuiWindow* w = ctx->ActiveIdWindow; w; w = w->ParentWindow)
                if (w == timelineWindow) {
                    timelineItemActive = true;
                    break;
                }
        const bool shouldBlockInput = !scrollbarDragging && (popupBlocking || (!timelineItemActive && !timelineHovered && anyMouseActivity));

        bool savedMouseDown[5];
        float savedMouseWheel = 0.0f, savedMouseWheelH = 0.0f;
        if (shouldBlockInput) {
            for (int i = 0; i < 5; ++i) { savedMouseDown[i] = io.MouseDown[i]; io.MouseDown[i] = false; }
            savedMouseWheel = io.MouseWheel; savedMouseWheelH = io.MouseWheelH;
            io.MouseWheel = 0.0f; io.MouseWheelH = 0.0f;
        }

        // ImTimeline never sees a press that starts in the clip lanes: it would drag whichever
        // clip the press lands on, and clips move only through their grips (below). Presses on
        // the ruler and the scrollbar still reach it. Empty-space selection owns its gesture
        // the same way, even when it crosses a clip.
        const ImVec2 pressedAt = io.MouseClickedPos[0];
        const bool pressInLanes = io.MouseDown[0] && !scrollbarDragging &&
            pressedAt.x >= clipAreaMinX && pressedAt.x <= clipAreaMaxX &&
            pressedAt.y >= clipAreaMinY &&
            pressedAt.y <= clipAreaMaxY - static_cast<float>(timeline_.style.ScrollbarThickness);
        const bool hideFromTimeline = pressInLanes || timeline_.marquee.active ||
            timeline_.rangeDrag.active || timeline_.gripDrag.active ||
            timeline_.loopDrag.mode != TimelineState::LoopDrag::Mode::None;
        auto& appModel = uapmd_app::AppModel::instance();
        const int32_t playheadFrame = currentPlayheadFrame(appModel, axis_);
        if (follow_playhead_ && !anyMouseActivity && !popupBlocking && !scrollbarDragging &&
            !hideFromTimeline && appModel.transport().isPlaying())
            pageToPlayhead(playheadFrame);

        const bool savedSelectionMouseDown = io.MouseDown[0];
        if (hideFromTimeline)
            io.MouseDown[0] = false;
        if (!timeline_.widget->IsDragging())
            timeline_.widget->SelectNode(nullptr);
        timeline_.widget->DrawTimeline();
        if (hideFromTimeline)
            io.MouseDown[0] = savedSelectionMouseDown;

        if (shouldBlockInput) {
            for (int i = 0; i < 5; ++i) io.MouseDown[i] = savedMouseDown[i];
            io.MouseWheel = savedMouseWheel; io.MouseWheelH = savedMouseWheelH;
        }

        if (clipAreaMaxX > clipAreaMinX)
            drawRuler(context, clipAreaMinX, clipAreaMinY, clipAreaMaxX, clipAreaMaxY, winPos.y);

        if (clipAreaMaxX > clipAreaMinX && clipAreaMinY > winPos.y) {
            renderLoopRegion(context, winPos.y, clipAreaMinY,
                clipAreaMaxY - static_cast<float>(timeline_.style.ScrollbarThickness), clipAreaMaxX,
                timelineHovered && !shouldBlockInput);
            drawPlayheadIndicator(playheadFrame, winPos.y, clipAreaMinY, clipAreaMaxY, context.uiScale);
        }

        const ImVec2 headerMousePos = ImGui::GetMousePos();
        if (timelineHovered &&
            headerMousePos.x >= clipAreaMinX && headerMousePos.x <= clipAreaMaxX &&
            headerMousePos.y >= winPos.y && headerMousePos.y < clipAreaMinY &&
            ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
            const float scale = timeline_.widget->GetScale();
            if (scale > 0.0f) {
                const double frame =
                    static_cast<double>(timeline_.widget->GetStartTimestamp()) +
                    static_cast<double>((headerMousePos.x - clipAreaMinX) / scale);
                uapmd_app::AppModel::instance().transport().jump(axis_.secondsFromFrame(frame));
            }
        }

        // Determine hovered track from selected section
        const int32_t selectedSection = timeline_.widget->GetSelectedSection();
        int32_t hoveredTrackIndex = -1;
        if (selectedSection >= 0 && selectedSection < static_cast<int32_t>(timeline_.sectionToTrack.size()))
            hoveredTrackIndex = timeline_.sectionToTrack[static_cast<size_t>(selectedSection)];

        // Shared hit-testing helpers, used by both the double-click and range-drag interactions.
        auto sectionTopYFor = [&](int32_t trackIdx) -> float {
            float y = clipAreaMinY;
            for (int32_t si = 0; si < static_cast<int32_t>(timeline_.sectionToTrack.size()); ++si) {
                if (timeline_.sectionToTrack[static_cast<size_t>(si)] == trackIdx)
                    break;
                y += timeline_.widget->GetSectionDisplayProperties(si).mHeight + kTimelineSectionSpacing;
            }
            return y;
        };
        auto sectionHeightFor = [&](int32_t trackIdx) -> float {
            for (int32_t si = 0; si < static_cast<int32_t>(timeline_.sectionToTrack.size()); ++si)
                if (timeline_.sectionToTrack[static_cast<size_t>(si)] == trackIdx)
                    return timeline_.widget->GetSectionDisplayProperties(si).mHeight;
            return 0.0f;
        };
        auto isOverClipNode = [&](int32_t trackIdx, ImVec2 pos, float scale, double startFrame, int32_t* outClipId) -> bool {
            const float sectionTopY = sectionTopYFor(trackIdx);
            const float sfOffset = clipAreaMinX - static_cast<float>(startFrame) * scale;
            for (const auto& [nodeId, ref] : timeline_.nodeToClip) {
                if (ref.trackIndex != trackIdx) continue;
                auto* node = timeline_.widget->FindNodeByNodeID(nodeId);
                if (!node) continue;
                const float nMinX = sfOffset + static_cast<float>(node->start) * scale;
                const float nMaxX = sfOffset + static_cast<float>(node->end + 1) * scale;
                // Also check Y so overlapping clips in different lanes are disambiguated.
                const float nodeH = node->displayProperties.mHeight > 0.0f
                    ? node->displayProperties.mHeight
                    : sectionHeightFor(trackIdx);
                const float nMinY = sectionTopY + node->displayProperties.yOffset;
                const float nMaxY = nMinY + nodeH;
                if (pos.x >= std::max(nMinX, clipAreaMinX) && pos.x <= std::min(nMaxX, clipAreaMaxX) &&
                    pos.y >= nMinY && pos.y <= nMaxY) {
                    if (outClipId) *outClipId = ref.clipId;
                    return true;
                }
            }
            return false;
        };

        // Double-click interaction
        const ImVec2 mousePos = ImGui::GetMousePos();
        const bool mouseInClipArea = mousePos.x >= clipAreaMinX && mousePos.x <= clipAreaMaxX &&
                                     mousePos.y >= clipAreaMinY && mousePos.y <= clipAreaMaxY;

        // Right-click does not update ImTimeline's selected section. Resolve the
        // destination from the pointer, rather than a previously clicked track.
        hoveredTrackIndex = -1;
        if (mouseInClipArea)
            for (const auto trackIndex : timeline_.sectionToTrack) {
                const float top = sectionTopYFor(trackIndex);
                if (mousePos.y >= top && mousePos.y < top + sectionHeightFor(trackIndex)) {
                    hoveredTrackIndex = trackIndex;
                    break;
                }
            }

        // Use the same visible node geometry for selection in seconds and beats views.
        std::vector<TimelineClipHitBox> selectionBoxes;
        const float selectionScale = timeline_.widget->GetScale();
        const float selectionOffset = clipAreaMinX -
            static_cast<float>(timeline_.widget->GetStartTimestamp()) * selectionScale;
        for (const auto& [nodeId, ref] : timeline_.nodeToClip) {
            if (ref.trackIndex < 0)
                continue;
            const auto* node = timeline_.widget->FindNodeByNodeID(nodeId);
            if (!node)
                continue;
            const float top = sectionTopYFor(ref.trackIndex) + node->displayProperties.yOffset;
            const float height = node->displayProperties.mHeight > 0.0f
                ? node->displayProperties.mHeight : sectionHeightFor(ref.trackIndex);
            const ImVec2 min(selectionOffset + static_cast<float>(node->start) * selectionScale, top);
            const ImVec2 max(selectionOffset + static_cast<float>(node->end + 1) * selectionScale, top + height);
            // Keep gesture hit boxes unchanged; the rendered outline follows
            // ImTimeline's padded child origin, height policy and accent inset.
            const float visualTop = top + timeline_.widget->mContentAreaRect.Min.y + 1.0f - clipAreaMinY;
            const float visualHeight = static_cast<float>(static_cast<size_t>(
                node->mFlags.test(eTimelineNodeFlags::TimelineNodeFlags_AutofitHeight)
                    ? sectionHeightFor(ref.trackIndex) : node->displayProperties.mHeight))
                - node->displayProperties.AccentThickness;
            const float visualOffsetX = timeline_.widget->mContentAreaRect.Min.x + timeline_.style.LegendWidth - clipAreaMinX;
            selectionBoxes.push_back({{ref.trackIndex, ref.clipId}, min, max,
                {min.x + visualOffsetX, visualTop}, {max.x + visualOffsetX, visualTop + visualHeight},
                node->displayProperties.BorderRadius, node->displayProperties.BorderThickness});
        }
        const bool gripOwnsGesture = renderClipGrips(context, selectionBoxes,
            {clipAreaMinX, clipAreaMinY}, {clipAreaMaxX, clipAreaMaxY},
            timelineHovered && mouseInClipArea && !shouldBlockInput);
        if (context.document && timelineHovered &&
            (ImGui::IsMouseClicked(ImGuiMouseButton_Left) || ImGui::IsMouseClicked(ImGuiMouseButton_Right)))
            context.document->selections().setActiveContext(context.document->selections().defaultContext());
        const auto marqueeSelected = timeline_.marquee.render(context.clipActions, selectionBoxes,
            {clipAreaMinX, clipAreaMinY}, {clipAreaMaxX, clipAreaMaxY},
            timelineHovered && !shouldBlockInput && !gripOwnsGesture, context.uiScale);

        // A long press opens the menus the desktop reaches by right-click, and takes the
        // gesture away from the selection drag it had started out as.
        const bool longPress = timeline_.longPress.fired(
            timelineHovered && mouseInClipArea && hoveredTrackIndex != -1 && !shouldBlockInput && !gripOwnsGesture);
        if (longPress) {
            timeline_.marquee.active = false;
            timeline_.rangeDrag = {};
        }

        int32_t requestedContextTrack = -1;
        int32_t requestedAddClipTrack = -1;

        if (timelineHovered && mouseInClipArea && hoveredTrackIndex != -1 &&
            (longPress || ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left) ||
             ImGui::IsMouseClicked(ImGuiMouseButton_Right))) {
            auto& trackState = windows_[hoveredTrackIndex];
            const float scale = timeline_.widget->GetScale();
            const double startFrame = static_cast<double>(timeline_.widget->GetStartTimestamp());
            bool clipUnderMouse = false;
            if (scale > 0.0f) {
                int32_t hitClipId = -1;
                clipUnderMouse = isOverClipNode(hoveredTrackIndex, mousePos, scale, startFrame, &hitClipId);
                if (clipUnderMouse) {
                    trackState.contextMenuClipId = hitClipId;
                    if (context.selectMidiClip)
                        context.selectMidiClip(hoveredTrackIndex, hitClipId);
                    requestedContextTrack = hoveredTrackIndex;
                }
            }
            // Always record the clicked timeline position so "Add an Empty MIDI2 Clip Here" works
            // even when the click lands on an existing clip.
            if (scale > 0.0f) {
                const float clippedX = std::clamp(mousePos.x, clipAreaMinX, clipAreaMaxX);
                const double clickedFrame =
                    startFrame + static_cast<double>((clippedX - clipAreaMinX) / scale);
                const double maxSeconds = axis_.secondsFromFrame(
                    static_cast<double>(timeline_.widget->GetMaxFrame()));
                trackState.requestedAddPosition =
                    std::clamp(axis_.secondsFromFrame(clickedFrame), 0.0, maxSeconds);
                if (!clipUnderMouse)
                    requestedAddClipTrack = hoveredTrackIndex;
            }
        }

        // Range-selection drag: click-drag across empty space (not on an existing node) within
        // a track's lane selects a time range, offering "Add New MIDI Clip"/"Add Empty Audio
        // Clip" sized to that range on release. Locked to the track the drag started on.
        // Shares the drag with the clip marquee above: whichever the drag turns out to mean --
        // clips crossed, or empty space -- acts on release, never both.
        int32_t requestedRangeTrack = -1;
        {
            const float scale = timeline_.widget->GetScale();
            const double startFrame = static_cast<double>(timeline_.widget->GetStartTimestamp());
            if (scale > 0.0f) {
                const float clippedX = std::clamp(mousePos.x, clipAreaMinX, clipAreaMaxX);
                const int32_t frameUnderMouse = static_cast<int32_t>(std::llround(
                    startFrame + static_cast<double>((clippedX - clipAreaMinX) / scale)));

                const bool mouseClicked = timelineHovered && mouseInClipArea && hoveredTrackIndex != -1 &&
                    !shouldBlockInput && !gripOwnsGesture && ImGui::IsMouseClicked(ImGuiMouseButton_Left);
                const bool overNode = mouseClicked && isOverClipNode(hoveredTrackIndex, mousePos, scale, startFrame, nullptr);

                updateRangeSelectionDrag(timeline_.rangeDrag, ImGui::IsMouseDown(ImGuiMouseButton_Left),
                                          mouseClicked, overNode, hoveredTrackIndex, frameUnderMouse);

                // The marquee draws its own rectangle for the same drag; the lane-height
                // overlay would only duplicate it. Alt-drag runs the range alone and shows it.
                if (timeline_.rangeDrag.active && !timeline_.marquee.active) {
                    drawRangeSelectionOverlay(clipAreaMinX, scale, static_cast<float>(startFrame),
                        sectionTopYFor(timeline_.rangeDrag.trackIndex), sectionHeightFor(timeline_.rangeDrag.trackIndex));
                }

                // Escape cancels the whole gesture, matching the marquee it is paired with.
                if (timeline_.rangeDrag.active && ImGui::IsKeyPressed(ImGuiKey_Escape))
                    timeline_.rangeDrag = {};

                if (ImGui::IsMouseReleased(ImGuiMouseButton_Left) && timeline_.rangeDrag.active) {
                    int32_t rTrack = -1, rStart = 0, rEnd = 0;
                    const float pixelsDragged = std::abs(static_cast<float>(
                        timeline_.rangeDrag.currentFrame - timeline_.rangeDrag.anchorFrame)) * scale;
                    // finishRangeSelectionDrag is what ends the drag, so it runs either way; a
                    // drag that caught clips was a selection and stops there, while one that came
                    // up empty goes on to offer a new clip filling its span.
                    const bool isRange = finishRangeSelectionDrag(timeline_.rangeDrag, pixelsDragged,
                                                  4.0f * context.uiScale, rTrack, rStart, rEnd);
                    if (isRange && marqueeSelected.value_or(0u) == 0u) {
                        auto& trackState = windows_[rTrack];
                        const double maxSeconds = axis_.secondsFromFrame(
                            static_cast<double>(timeline_.widget->GetMaxFrame()));
                        trackState.requestedRangeStart = std::clamp(
                            axis_.secondsFromFrame(static_cast<double>(rStart)), 0.0, maxSeconds);
                        trackState.requestedRangeEnd = std::clamp(
                            axis_.secondsFromFrame(static_cast<double>(rEnd)), 0.0, maxSeconds);
                        if (context.document) {
                            auto& service = context.document->selections();
                            uapmd::TimelineSelectionRegion region;
                            region.start_seconds = trackState.requestedRangeStart;
                            region.end_seconds = trackState.requestedRangeEnd;
                            region.track_ids = std::vector<uapmd::ProjectObjectId>{};
                            auto ids = context.document->view().trackIds();
                            if (auto master = context.document->view().masterTrackId())
                                ids.push_back(*master);
                            for (const auto& id : ids)
                                if (auto track = context.document->view().getTrack(id); track && track->trackIndex == rTrack)
                                    region.track_ids->push_back(id);
                            service.replace(service.defaultContext(), {{}, {region}});
                            service.setActiveContext(service.defaultContext());
                        }
                        requestedRangeTrack = rTrack;
                    }
                }
            }
        }

        if (context.document && !timeline_.rangeDrag.active) {
            auto& service = context.document->selections();
            const auto selection = service.snapshot(service.defaultContext());
            if (selection)
                for (const auto& value : selection->regions)
                    if (const auto* region = std::get_if<uapmd::TimelineSelectionRegion>(&value)) {
                        const float scale = timeline_.widget->GetScale();
                        const float first = static_cast<float>(timeline_.widget->GetStartTimestamp());
                        const float x0 = std::clamp(clipAreaMinX + static_cast<float>(axis_.frameFromSeconds(region->start_seconds) - first) * scale, clipAreaMinX, clipAreaMaxX);
                        const float x1 = std::clamp(clipAreaMinX + static_cast<float>(axis_.frameFromSeconds(region->end_seconds) - first) * scale, clipAreaMinX, clipAreaMaxX);
                        auto ids = region->track_ids.value_or(context.document->view().trackIds());
                        for (const auto& id : ids)
                            if (auto track = context.document->view().getTrack(id)) {
                                const float top = sectionTopYFor(track->trackIndex);
                                const float height = sectionHeightFor(track->trackIndex);
                                if (height > 0 && x1 >= x0)
                                    timelineSelectionDrawList()->AddRectFilled({x0, top}, {x1, top + height}, IM_COL32(255, 255, 255, 40));
                            }
                    }
        }

        // Open & render per-track context menus
        for (int32_t trackIndex : timeline_.sectionToTrack) {
            auto it = windows_.find(trackIndex);
            if (it == windows_.end()) continue;
            auto& trackState = it->second;

            const std::string clipPopupId = std::format("TimelineClipContext##{}", trackIndex);
            const std::string addPopupId  = std::format("TimelineAddClipContext##{}", trackIndex);
            const std::string rangePopupId = std::format("TimelineRangeAddContext##{}", trackIndex);

            if (trackIndex == requestedContextTrack)
                ImGui::OpenPopup(clipPopupId.c_str());
            if (trackIndex == requestedAddClipTrack)
                ImGui::OpenPopup(addPopupId.c_str());
            if (trackIndex == requestedRangeTrack)
                ImGui::OpenPopup(rangePopupId.c_str());

            if (ImGui::BeginPopup(clipPopupId.c_str())) {
                const ClipRow* contextClip = nullptr;
                if (trackState.contextMenuClipId != -1) {
                    auto rowIt = std::find_if(trackState.displayClips.begin(), trackState.displayClips.end(),
                        [id = trackState.contextMenuClipId](const ClipRow& r) { return r.clipId == id; });
                    if (rowIt != trackState.displayClips.end())
                        contextClip = &(*rowIt);
                }
                if (!contextClip) {
                    ImGui::TextDisabled("Clip not available.");
                } else {
                    const bool canDump = (contextClip->isMasterTrack && static_cast<bool>(context.showMasterTrackDump)) ||
                                        (contextClip->isMidiClip && static_cast<bool>(context.showMidiClipDump));
                    if (!canDump) ImGui::BeginDisabled();
                    if (contextActionMenuItem("Show Dump List")) {
                        if (contextClip->isMasterTrack && context.showMasterTrackDump) context.showMasterTrackDump();
                        else if (context.showMidiClipDump) context.showMidiClipDump(trackIndex, contextClip->clipId);
                        ImGui::CloseCurrentPopup();
                    }
                    if (!canDump) ImGui::EndDisabled();

                    const bool canAudio = !contextClip->isMasterTrack && !contextClip->isMidiClip && static_cast<bool>(context.showAudioClipEvents);
                    if (!canAudio) ImGui::BeginDisabled();
                    if (contextActionMenuItem("Edit Audio Events")) {
                        if (context.showAudioClipEvents) context.showAudioClipEvents(trackIndex, contextClip->clipId);
                        ImGui::CloseCurrentPopup();
                    }
                    if (!canAudio) ImGui::EndDisabled();

                    const bool canRoll = contextClip->isMidiClip && static_cast<bool>(context.showPianoRoll);
                    if (!canRoll) ImGui::BeginDisabled();
                    if (contextActionMenuItem("Open Piano Roll")) {
                        if (context.showPianoRoll) context.showPianoRoll(trackIndex, contextClip->clipId);
                        ImGui::CloseCurrentPopup();
                    }
                    if (!canRoll) ImGui::EndDisabled();

                    const bool canStep = contextClip->isMidiClip && static_cast<bool>(context.showStepSequencer);
                    if (!canStep) ImGui::BeginDisabled();
                    if (contextActionMenuItem("Open Step Sequencer")) {
                        if (context.showStepSequencer)
                            context.showStepSequencer(trackIndex, contextClip->clipId);
                        ImGui::CloseCurrentPopup();
                    }
                    if (!canStep) ImGui::EndDisabled();

                    if (context.clipActions.renderMenu)
                        context.clipActions.renderMenu(trackIndex, contextClip->clipId, trackState.requestedAddPosition);

                    if (contextClip->clipId >= 0) {
                        const bool enabled = !context.clipEnabled || context.clipEnabled(trackIndex, contextClip->clipId);
                        if (contextActionMenuItem(enabled ? "Disable Clip" : "Enable Clip")) {
                            if (context.setClipEnabled)
                                context.setClipEnabled(trackIndex, contextClip->clipId, !enabled);
                            ImGui::CloseCurrentPopup();
                        }
                    }

                    if (context.renderClipCommands)
                        context.renderClipCommands(trackIndex, contextClip->clipId,
                                                   contextClip->isMidiClip, contextClip->isMasterTrack);

                    if (!contextClip->isMasterTrack) {
                        ImGui::Separator();
                        if (contextActionMenuItem("Add an Empty MIDI2 Clip Here")) {
                            if (context.addBlankMidiClipAtPosition)
                                context.addBlankMidiClipAtPosition(trackIndex, trackState.requestedAddPosition);
                            ImGui::CloseCurrentPopup();
                        }
                        if (contextActionMenuItem("Add Empty Audio Clip Here")) {
                            if (context.addEmptyAudioClip)
                                context.addEmptyAudioClip(trackIndex, trackState.requestedAddPosition);
                            ImGui::CloseCurrentPopup();
                        }
                        if (contextActionMenuItem("Create Audio Clip From File Here...")) {
                            if (context.addAudioClip)
                                context.addAudioClip(trackIndex, trackState.requestedAddPosition);
                            ImGui::CloseCurrentPopup();
                        }
                        if (contextActionMenuItem("Import SMF Here...")) {
                            if (context.addSmfClip)
                                context.addSmfClip(trackIndex, trackState.requestedAddPosition);
                            ImGui::CloseCurrentPopup();
                        }
                    }
                }
                ImGui::EndPopup();
            }

            if (ImGui::BeginPopup(addPopupId.c_str())) {
                if (context.clipActions.renderMenu)
                    context.clipActions.renderMenu(trackIndex, -1, trackState.requestedAddPosition);
                const bool isMasterTrack = (trackIndex == uapmd::kMasterTrackIndex);
                if (contextActionMenuItem("Track Details...", isVisible(trackIndex))) {
                    showWindow(trackIndex);
                    if (context.refreshClips) context.refreshClips(trackIndex);
                    ImGui::CloseCurrentPopup();
                }
                ImGui::Separator();
                if (contextActionMenuItem("Add an Empty MIDI2 Clip")) {
                    if (context.addBlankMidiClipAtPosition)
                        context.addBlankMidiClipAtPosition(trackIndex, trackState.requestedAddPosition);
                    ImGui::CloseCurrentPopup();
                }
                if (!isMasterTrack) {
                    ImGui::Separator();
                    if (contextActionMenuItem("Add Empty Audio Clip")) {
                        if (context.addEmptyAudioClip) context.addEmptyAudioClip(trackIndex, trackState.requestedAddPosition);
                        ImGui::CloseCurrentPopup();
                    }
                    if (contextActionMenuItem("Create Audio Clip From File...")) {
                        if (context.addAudioClip) context.addAudioClip(trackIndex, trackState.requestedAddPosition);
                        ImGui::CloseCurrentPopup();
                    }
                }
                ImGui::Separator();
                if (contextActionMenuItem("Add a MIDI Clip from File...")) {
                    if (context.addSmfClip) context.addSmfClip(trackIndex, trackState.requestedAddPosition);
                    ImGui::CloseCurrentPopup();
                }
                if (!isMasterTrack) {
                    if (contextActionMenuItem("Add MIDI2 Clip from File...")) {
                        if (context.addSmf2Clip) context.addSmf2Clip(trackIndex);
                        ImGui::CloseCurrentPopup();
                    }
                    ImGui::Separator();
                    if (contextActionMenuItem("Clear All")) {
                        if (context.clearAllClips) context.clearAllClips(trackIndex);
                        ImGui::CloseCurrentPopup();
                    }
                }
                ImGui::EndPopup();
            }

            if (trackIndex != uapmd::kMasterTrackIndex && ImGui::BeginPopup(rangePopupId.c_str())) {
                if (contextActionMenuItem("Add New MIDI Clip")) {
                    if (context.addBlankMidiClipInRange)
                        context.addBlankMidiClipInRange(trackIndex, trackState.requestedRangeStart, trackState.requestedRangeEnd);
                    ImGui::CloseCurrentPopup();
                }
                if (contextActionMenuItem("Add Empty Audio Clip")) {
                    if (context.addEmptyAudioClipInRange)
                        context.addEmptyAudioClipInRange(trackIndex, trackState.requestedRangeStart, trackState.requestedRangeEnd);
                    ImGui::CloseCurrentPopup();
                }
                ImGui::Separator();
                if (contextActionMenuItem("Set Loop to Range")) {
                    uapmd_app::AppModel::instance().transport().setLoop(
                        trackState.requestedRangeStart, trackState.requestedRangeEnd);
                    ImGui::CloseCurrentPopup();
                }
                ImGui::EndPopup();
            }
        }
    }
    ImGui::EndChild();
    ImGui::PopStyleVar();
}

void SequenceEditor::fitToSpan(double spanSeconds, float visibleWidthPixels) {
    if (spanSeconds <= 0.0)
        return;
    // No render has happened yet to know the real visible width (e.g. fitting right after a
    // project load, before the timeline widget's first frame) -- defer until renderTimeline
    // knows the actual width, rather than silently doing nothing.
    if (!timeline_.widget || visibleWidthPixels <= 0.0f) {
        timeline_.hasPendingFit = true;
        timeline_.pendingFitSpanSeconds = spanSeconds;
        return;
    }
    const double spanFrames =
        static_cast<double>(axis_.frameFromSeconds(spanSeconds));
    if (spanFrames <= 0.0)
        return;
    const float idealScale = static_cast<float>(visibleWidthPixels / spanFrames);
    const float fitted = std::clamp(idealScale, axis_.minScale(), axis_.maxScale());
    timeline_.widget->SetScale(fitted);
    timeline_.hasExplicitZoom = true;
    timeline_.hasPendingFit = false;
}

void SequenceEditor::rebuildTimeline(const RenderContext& context, float laneHeight) {
    // rebuildTimeline replaces the Timeline object outright, so an explicit zoom has to be
    // captured from the outgoing object and re-applied to the new one -- hasExplicitZoom alone
    // only prevents the *default* from being set below, it doesn't carry the value across.
    // After reset() there is no outgoing object, and the value comes from keptScale instead.
    // Both are gated on hasExplicitZoom, so the scale setAxisMode invalidates stays discarded.
    const float preservedScale = !timeline_.hasExplicitZoom ? -1.0f
        : (timeline_.widget ? timeline_.widget->GetScale() : timeline_.keptScale);
    timeline_.widget = std::make_unique<ImTimeline::Timeline>();
    timeline_.nodeToClip.clear();
    timeline_.gripDrag = {};
    timeline_.sectionToTrack.clear();

    timeline_.widget->mFlags.set(TimelineFlags_SkipTimelineRebuild, true);

    ImTimelineStyle style;
    const ImGuiStyle& imguiStyle = ImGui::GetStyle();
    const ImVec4 frameBg = imguiStyle.Colors[ImGuiCol_FrameBg];
    const ImVec4 childBg = imguiStyle.Colors[ImGuiCol_ChildBg];
    const ImVec4 windowBg = imguiStyle.Colors[ImGuiCol_WindowBg];
    const ImVec4 header = imguiStyle.Colors[ImGuiCol_Header];
    const ImVec4 headerHovered = imguiStyle.Colors[ImGuiCol_HeaderHovered];
    const ImVec4 text = imguiStyle.Colors[ImGuiCol_Text];
    const ImVec4 textDisabled = imguiStyle.Colors[ImGuiCol_TextDisabled];

    style.LegendWidth = context.legendWidth;
    style.HeaderHeight = static_cast<int>(24.0f * context.uiScale);
    style.ScrollbarThickness = static_cast<int>(12.0f * context.uiScale);
    style.SeekbarWidth = 2.0f * context.uiScale;
    style.HasSeekbar = false;
    // The position controller in the navigation row above the timeline supersedes ImTimeline's
    // built-in bottom scrollbar (its thumb drag was the same operation); disable to avoid two
    // competing pan controls and reclaim the vertical space.
    style.HasScrollbar = false;
    style.HeaderBackgroundColor = ImGui::GetColorU32(mixColor(frameBg, windowBg, 0.35f));
    // ImTimeline's header can only print the raw frame index, which on either axis is a unit
    // nobody reads in (a millisecond, a 96th of a beat). Make its ticks and labels invisible and
    // let TimelineAxis::drawRuler put a real ruler in the same strip.
    style.HeaderTimeStampColor = IM_COL32(0, 0, 0, 0);
    style.LegendTextColor = ImGui::GetColorU32(withAlpha(textDisabled, 1.0f));
    style.SectionBackgroundColor = ImGui::GetColorU32(mixColor(childBg, frameBg, 0.65f));
    style.SectionBackgroundHoveredColor = ImGui::GetColorU32(withAlpha(headerHovered, 0.18f));
    style.SelectedNodeOutlineColor = ImGui::GetColorU32(mixColor(headerHovered, text, 0.15f));
    style.NodeHoveredOverlayColor = ImGui::GetColorU32(withAlpha(headerHovered, 0.14f));
    style.ScrollbarBackgroundColor = ImGui::GetColorU32(mixColor(windowBg, childBg, 0.55f));
    style.ScrollbarTrackColor = ImGui::GetColorU32(mixColor(frameBg, childBg, 0.75f));
    style.ScrollbarThumbColor = ImGui::GetColorU32(withAlpha(textDisabled, 0.55f));
    style.ScrollbarThumbHoveredColor = ImGui::GetColorU32(withAlpha(textDisabled, 0.8f));
    style.ScrollbarHandleColor = ImGui::GetColorU32(withAlpha(text, 0.18f));
    style.ScrollbarHandleHoveredColor = ImGui::GetColorU32(withAlpha(text, 0.32f));
    style.SeekbarColor = ImGui::GetColorU32(withAlpha(text, 0.9f));
    timeline_.widget->SetTimelineStyle(style);
    timeline_.style = style;
    timeline_.laneHeight = laneHeight;
    timeline_.sectionsHeight = 0.0f;

    const auto sortedTracks = sortedTrackIndices(context);
    timeline_.sectionToTrack = sortedTracks;

    int32_t maxFrame = 0;

    for (int32_t sectionIdx = 0; sectionIdx < static_cast<int32_t>(sortedTracks.size()); ++sectionIdx) {
        const int32_t trackIndex = sortedTracks[static_cast<size_t>(sectionIdx)];
        auto& state = windows_[trackIndex];

        std::string sectionName = (trackIndex == uapmd::kMasterTrackIndex)
            ? std::string("Master Track")
            : std::format("Track {}", trackIndex + 1);

        if (context.renderLegendContent) {
            auto legendView = std::make_shared<TrackLegendNodeView>();
            legendView->trackIndex = trackIndex;
            legendView->renderContent = context.renderLegendContent;
            timeline_.widget->InitializeTimelineSectionEx(sectionIdx, sectionName, nullptr, nullptr, legendView);
        } else {
            timeline_.widget->InitializeTimelineSection(sectionIdx, sectionName);
        }
        timeline_.widget->SetTimelineName(sectionIdx, sectionName);

        // Greedy lane assignment distributes overlapping clips into separate vertical lanes
        // within the same section (see TimelineLaneAssignment.hpp for the algorithm).
        std::vector<LaneAssignmentInput> laneInputs;
        laneInputs.reserve(state.displayClips.size());
        for (const auto& c : state.displayClips)
            laneInputs.push_back({c.clipId, c.timelineStart, c.timelineEnd});
        int numLanes = 1;
        std::unordered_map<int32_t, int> clipLaneMap = assignLanes(laneInputs, numLanes);
        const float sectionHeight = numLanes * laneHeight;

        auto& props = timeline_.widget->GetSectionDisplayProperties(sectionIdx);
        props.mHeight = sectionHeight;
        props.mBackgroundColor = ImGui::GetColorU32(mixColor(frameBg, header, 0.20f));
        props.mBackgroundColorTwo = ImGui::GetColorU32(mixColor(childBg, header, 0.10f));
        const auto properties = trackProperties(trackIndex, context);
        if (properties.color) {
            const auto rgb = *properties.color;
            const ImVec4 color((rgb >> 16) / 255.0f, ((rgb >> 8) & 0xFF) / 255.0f,
                               (rgb & 0xFF) / 255.0f, 1.0f);
            props.mBackgroundColor = ImGui::GetColorU32(mixColor(frameBg, color, 0.35f));
            props.mBackgroundColorTwo = ImGui::GetColorU32(mixColor(childBg, color, 0.20f));
        }
        props.mForegroundColor = ImGui::GetColorU32(withAlpha(text, 1.0f));
        props.BorderRadius = 6.0f * context.uiScale;
        props.BorderThickness = 1.0f;
        props.AccentThickness = 8;
        timeline_.widget->SetTimelineHeight(sectionIdx, sectionHeight);
        timeline_.sectionsHeight += sectionHeight + kTimelineSectionSpacing;

        for (const auto& clip : state.displayClips) {
            const int lane = clipLaneMap.count(clip.clipId) ? clipLaneMap.at(clip.clipId) : 0;

            TimelineNode node;
            node.Setup(sectionIdx, clip.timelineStart, clip.timelineEnd, sectionName);
            node.displayProperties = props;
            node.displayProperties.yOffset = lane * laneHeight;
            node.mFlags.set(eTimelineNodeFlags::TimelineNodeFlags_UseSectionBackground, true);
            // With multiple lanes each node has a fixed lane height; with a single lane
            // keep AutofitHeight so the node fills the section as before.
            if (numLanes > 1) {
                node.mFlags.set(eTimelineNodeFlags::TimelineNodeFlags_AutofitHeight, false);
                node.displayProperties.mHeight = laneHeight - 2.0f; // 2 px gap between lanes
            } else {
                node.mFlags.set(eTimelineNodeFlags::TimelineNodeFlags_AutofitHeight, true);
            }
            node.mFlags.set(eTimelineNodeFlags::TimelineNodeFlags_MoveSurroundingNodesToTheRight, false);
            node.mFlags.set(eTimelineNodeFlags::TimelineNodeFlags_MovedToDifferentTimeline, true);

            auto preview = ensureClipPreview(trackIndex, clip, state);
            auto clipLabel = clip.name.empty() ? std::format("Clip {}", clip.clipId) : clip.name;
            if (clip.isMasterTrack && clip.clipId >= 0 && context.clipEnabled && !context.clipEnabled(trackIndex, clip.clipId))
                clipLabel = "(disabled) " + clipLabel;
            auto customNode = createClipContentNode(preview, context.uiScale, clipLabel);
            if (customNode)
                node.InitalizeCustomNode(customNode);

            auto* addedNode = timeline_.widget->AddNewNode(&node);
            if (addedNode) {
                addedNode->mFlags.set(eTimelineNodeFlags::TimelineNodeFlags_MovedToDifferentTimeline, false);
                addedNode->mFlags.set(eTimelineNodeFlags::TimelineNodeFlags_MoveSurroundingNodesToTheRight, false);
                timeline_.nodeToClip[addedNode->GetID()] = {trackIndex, clip.clipId};
            }
            maxFrame = std::max(maxFrame, clip.timelineEnd);
        }
    }

    if (maxFrame <= 0) maxFrame = axis_.frameFromSeconds(10.0);
    timeline_.widget->SetStartFrame(0);
    timeline_.widget->SetMaxFrame(maxFrame + axis_.trailingPadFrames());
    // Once the user (or fitToSpan) has set an explicit zoom, ordinary rebuilds (triggered by
    // any clip add/move/remove) must not reset it back to the default -- carry the prior scale
    // forward onto the new Timeline object instead.
    if (preservedScale >= 0.0f)
        timeline_.widget->SetScale(preservedScale);
    else
        timeline_.widget->SetScale(axis_.defaultScale(context.uiScale));
    timeline_.dirty = false;
}

void SequenceEditor::drawRuler(
    const RenderContext& context,
    float clipAreaMinX,
    float clipAreaMinY,
    float clipAreaMaxX,
    float clipAreaMaxY,
    float headerMinY
) const {
    if (!timeline_.widget)
        return;

    // Clips are positioned from ImTimeline's own content area, which sits inside a further child
    // window and is therefore inset from this window's rect. Anchoring the ruler to clipAreaMinX
    // instead would shift every bar line off the clips by that inset -- the same correction the
    // selection overlay makes above.
    const float nodeOriginX = timeline_.widget->mContentAreaRect.Min.x + timeline_.style.LegendWidth;
    TimelineAxis::RulerGeometry geometry;
    geometry.headerMinY = headerMinY;
    geometry.headerMaxY = clipAreaMinY;
    geometry.contentMinX = nodeOriginX;
    geometry.contentMaxX = std::max(nodeOriginX, timeline_.widget->mContentAreaRect.Max.x);
    geometry.contentMaxY = clipAreaMaxY;
    geometry.startFrame = static_cast<double>(timeline_.widget->GetStartTimestamp());
    geometry.scale = timeline_.widget->GetScale();
    geometry.uiScale = context.uiScale;
    geometry.headerDrawList = ImGui::GetWindowDrawList();
    // Same list the selection overlays use: ImTimeline fills its sections from an inner child
    // window, whose draw list renders after this window's, so anything meant to sit on top of the
    // lanes has to go there too.
    geometry.gridDrawList = timelineSelectionDrawList();
    axis_.drawRuler(geometry);
}

void SequenceEditor::renderClipRow(int32_t trackIndex, const ClipRow& clip, const RenderContext& context) {
    ImGui::TableNextRow();

    bool anchorChanged = false;
    bool originChanged = false;
    bool positionChanged = false;
    bool nameChanged = false;

    // Anchor column
    ImGui::TableSetColumnIndex(0);

    ImGui::SetNextItemWidth(-FLT_MIN);  // Use all available width in column
    anchorChanged = renderAnchorCombo(trackIndex, clip, context);

    // Origin column
    ImGui::TableSetColumnIndex(1);
    originChanged = renderOriginCombo(trackIndex, clip, context);

    // Position column
    ImGui::TableSetColumnIndex(2);
    positionChanged = renderPositionInput(trackIndex, clip, context);

    // Name column (editable)
    ImGui::TableSetColumnIndex(3);
    nameChanged = renderNameInput(trackIndex, clip, context);

    // Filename column (Change button first, then filename only)
    ImGui::TableSetColumnIndex(4);
    std::string changeButtonId = std::format("Change##{}", clip.clipId);
    if (remidy_imgui::metalButton(changeButtonId.c_str())) {
        if (context.changeClipFile) {
            context.changeClipFile(trackIndex, clip.clipId);
        }
    }
    ImGui::SameLine();
    ImGui::TextUnformatted(clip.filename.c_str());

    // Delete column
    ImGui::TableSetColumnIndex(5);
    std::string deleteId = std::format("Delete##{}",  clip.clipId);
    if (remidy_imgui::metalButton(deleteId.c_str())) {
        if (context.removeClip) {
            context.removeClip(trackIndex, clip.clipId);
        }
    }

    if (anchorChanged || originChanged || positionChanged || nameChanged) {
        auto refresh = context.refreshClips;
        if (refresh) {
            refresh(trackIndex);
        }
    }
}

bool SequenceEditor::renderAnchorCombo(int32_t trackIndex, const ClipRow& clip, const RenderContext& context) {
    bool changed = false;
    std::string anchorLabel = "Track";
    if (!clip.anchorReferenceId.empty()) {
        auto anchorOptions = getAnchorOptions(trackIndex, clip.clipId);
        for (const auto& option : anchorOptions) {
            if (option.clipReferenceId == clip.anchorReferenceId) {
                anchorLabel = option.label;
                break;
            }
        }
    }

    ImGui::SetNextItemWidth(-FLT_MIN);
    std::string comboId = std::format("##AnchorCombo{}", clip.clipId);
    if (remidy_imgui::metalBeginCombo(comboId.c_str(), anchorLabel.c_str())) {
        // Track anchor option
        bool isTrackAnchor = clip.anchorReferenceId.empty();
        if (UapmdSelectable("Track", isTrackAnchor)) {
            if (context.updateClip) {
                context.updateClip(trackIndex, clip.clipId, {}, clip.anchorOrigin, clip.position);
                changed = true;
            }
        }

        // Other clip anchors - show clip names
        auto anchorOptions = getAnchorOptions(trackIndex, clip.clipId);
        for (const auto& option : anchorOptions) {
            bool isSelected = (clip.anchorReferenceId == option.clipReferenceId);
            if (UapmdSelectable(option.label.c_str(), isSelected)) {
                if (context.updateClip) {
                    context.updateClip(trackIndex, clip.clipId, option.clipReferenceId, clip.anchorOrigin, clip.position);
                    changed = true;
                }
            }
        }

        ImGui::EndCombo();
    }

    return changed;
}

bool SequenceEditor::renderOriginCombo(int32_t trackIndex, const ClipRow& clip, const RenderContext& context) {
    bool changed = false;
    ImGui::SetNextItemWidth(-FLT_MIN);
    std::string originComboId = std::format("##OriginCombo{}", clip.clipId);
    if (remidy_imgui::metalBeginCombo(originComboId.c_str(), clip.anchorOrigin.c_str())) {
        bool isStart = (clip.anchorOrigin == "Start");
        if (UapmdSelectable("Start", isStart)) {
            if (context.updateClip) {
                context.updateClip(trackIndex, clip.clipId, clip.anchorReferenceId, "Start", clip.position);
                changed = true;
            }
        }

        bool isEnd = (clip.anchorOrigin == "End");
        if (UapmdSelectable("End", isEnd)) {
            if (context.updateClip) {
                context.updateClip(trackIndex, clip.clipId, clip.anchorReferenceId, "End", clip.position);
                changed = true;
            }
        }

        ImGui::EndCombo();
    }
    return changed;
}

bool SequenceEditor::renderPositionInput(int32_t trackIndex, const ClipRow& clip, const RenderContext& context) {
    bool changed = false;
    char posBuffer[64];
    strncpy(posBuffer, clip.position.c_str(), sizeof(posBuffer) - 1);
    posBuffer[sizeof(posBuffer) - 1] = '\0';

    ImGui::SetNextItemWidth(-FLT_MIN);
    std::string inputId = std::format("##PosInput{}", clip.clipId);
    if (ImGui::InputText(inputId.c_str(), posBuffer, sizeof(posBuffer), ImGuiInputTextFlags_EnterReturnsTrue)) {
        if (context.updateClip) {
            context.updateClip(trackIndex, clip.clipId, clip.anchorReferenceId, clip.anchorOrigin, std::string(posBuffer));
            changed = true;
        }
    }
    return changed;
}

bool SequenceEditor::renderNameInput(int32_t trackIndex, const ClipRow& clip, const RenderContext& context) {
    bool changed = false;
    using ClipBufferKey = std::pair<int32_t, int32_t>;
    static std::map<ClipBufferKey, std::array<char, 256>> nameBuffers;
    const ClipBufferKey bufferKey{trackIndex, clip.clipId};
    if (nameBuffers.find(bufferKey) == nameBuffers.end()) {
        nameBuffers[bufferKey] = {};
        strncpy(nameBuffers[bufferKey].data(), clip.name.c_str(), nameBuffers[bufferKey].size() - 1);
    }

    ImGui::SetNextItemWidth(-FLT_MIN);
    std::string nameInputId = std::format("##NameInput{}_{}", trackIndex, clip.clipId);
    if (ImGui::InputText(nameInputId.c_str(), nameBuffers[bufferKey].data(),
                        nameBuffers[bufferKey].size(), ImGuiInputTextFlags_EnterReturnsTrue)) {
        if (context.updateClipName) {
            context.updateClipName(trackIndex, clip.clipId, std::string(nameBuffers[bufferKey].data()));
            changed = true;
        }
    }
    return changed;
}

std::vector<SequenceEditor::AnchorOption> SequenceEditor::getAnchorOptions(int32_t trackIndex, int32_t currentClipId) const {
    std::vector<AnchorOption> options;
    for (const auto& [candidateTrackIndex, state] : windows_) {
        for (const auto& clip : state.displayClips) {
            if (clip.clipId <= 0)
                continue;
            if (candidateTrackIndex == trackIndex && clip.clipId == currentClipId)
                continue;

            AnchorOption option;
            option.trackIndex = candidateTrackIndex;
            option.clipReferenceId = clip.referenceId;
            const char* trackLabel = candidateTrackIndex == uapmd::kMasterTrackIndex ? "Master" : "Track";
            std::string clipLabel = clip.name.empty() ? std::format("Clip #{}", clip.clipId) : clip.name;
            option.label = candidateTrackIndex == uapmd::kMasterTrackIndex
                ? std::format("{}: {}", trackLabel, clipLabel)
                : std::format("{} {}: {}", trackLabel, candidateTrackIndex, clipLabel);
            options.push_back(std::move(option));
        }
    }

    std::sort(options.begin(), options.end(), [](const AnchorOption& a, const AnchorOption& b) {
        if (a.trackIndex != b.trackIndex)
            return a.trackIndex < b.trackIndex;
        return a.clipReferenceId < b.clipReferenceId;
    });
    return options;
}

void SequenceEditor::drawRangeSelectionOverlay(
    float clipAreaMinX,
    float scale,
    float startFrame,
    float sectionTopY,
    float sectionHeight
) const {
    if (!timeline_.rangeDrag.active || scale <= 0.0f || sectionHeight <= 0.0f)
        return;

    const float x0 = clipAreaMinX + (static_cast<float>(
        std::min(timeline_.rangeDrag.anchorFrame, timeline_.rangeDrag.currentFrame)) - startFrame) * scale;
    const float x1 = clipAreaMinX + (static_cast<float>(
        std::max(timeline_.rangeDrag.anchorFrame, timeline_.rangeDrag.currentFrame)) - startFrame) * scale;
    if (x1 <= x0)
        return;

    ImDrawList* drawList = timelineSelectionDrawList();
    drawList->AddRectFilled(ImVec2(x0, sectionTopY), ImVec2(x1, sectionTopY + sectionHeight), IM_COL32(255, 255, 255, 40));
    drawList->AddRect(ImVec2(x0, sectionTopY), ImVec2(x1, sectionTopY + sectionHeight), IM_COL32(255, 255, 255, 140), 0.0f, 1.5f);
}

void SequenceEditor::renderLoopRegion(const RenderContext& context, float headerMinY, float headerMaxY,
                                      float lanesMaxY, float contentMaxX, bool acceptsInput) {
    if (!timeline_.widget || headerMaxY <= headerMinY)
        return;
    const float scale = timeline_.widget->GetScale();
    if (scale <= 0.0f)
        return;
    using Mode = TimelineState::LoopDrag::Mode;
    auto& transport = uapmd_app::AppModel::instance().transport();
    auto& drag = timeline_.loopDrag;
    const double now = ImGui::GetTime();

    if (timeline_.pendingLoopToggleAt >= 0.0 && now >= timeline_.pendingLoopToggleAt) {
        timeline_.pendingLoopToggleAt = -1.0;
        transport.setLooping(!transport.isLooping());
    }

    // Same origin the ruler and the clips use (see drawRuler).
    const float originX = timeline_.widget->mContentAreaRect.Min.x + timeline_.style.LegendWidth;
    if (contentMaxX <= originX)
        return;
    const double startFrame = static_cast<double>(timeline_.widget->GetStartTimestamp());
    auto xOf = [&](double seconds) {
        return originX + static_cast<float>(
            (static_cast<double>(axis_.frameFromSeconds(seconds)) - startFrame) * static_cast<double>(scale));
    };
    auto secondsAt = [&](float x) {
        return std::max(0.0, axis_.secondsFromFrame(startFrame + static_cast<double>((x - originX) / scale)));
    };

    const ImVec2 mouse = ImGui::GetMousePos();
    const float handleReach = 5.0f * context.uiScale;
    // The band fills the lower part of the ruler, under the tick marks; the bar numbers stay clear above it.
    const float bandTop = headerMaxY - (headerMaxY - headerMinY) * 0.45f;
    const bool inHeader = mouse.x >= originX && mouse.x <= contentMaxX &&
        mouse.y >= headerMinY && mouse.y < headerMaxY;

    const double savedStart = transport.loopStartSeconds();
    const double savedEnd = transport.loopEndSeconds();
    const bool savedHasRegion = savedEnd > savedStart;

    // What a press at the pointer would do: an edge resizes, the band moves or toggles, anywhere else draws.
    Mode hoverMode = Mode::Create;
    if (savedHasRegion && inHeader) {
        const float x0 = xOf(savedStart), x1 = xOf(savedEnd);
        const bool nearStart = std::abs(mouse.x - x0) <= handleReach;
        const bool nearEnd = std::abs(mouse.x - x1) <= handleReach;
        if (nearStart && nearEnd)
            hoverMode = mouse.x >= (x0 + x1) * 0.5f ? Mode::End : Mode::Start;
        else if (nearStart)
            hoverMode = Mode::Start;
        else if (nearEnd)
            hoverMode = Mode::End;
        else if (mouse.x > x0 && mouse.x < x1 && mouse.y >= bandTop)
            hoverMode = Mode::Move;
    }

    if (acceptsInput && inHeader && drag.mode == Mode::None && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
        if (ImGui::GetIO().MouseClickedCount[ImGuiMouseButton_Left] >= 2) {
            // The second press of a double-click: it jumps the playhead, so the first was no toggle.
            timeline_.pendingLoopToggleAt = -1.0;
        } else {
            drag = {};
            drag.mode = hoverMode;
            drag.pressX = mouse.x;
            drag.pressSeconds = secondsAt(mouse.x);
            drag.originalStart = savedStart;
            drag.originalEnd = savedEnd;
            drag.start = savedStart;
            drag.end = savedEnd;
        }
    }

    if (drag.mode != Mode::None) {
        if (std::abs(mouse.x - drag.pressX) >= 4.0f * context.uiScale)
            drag.moved = true;
        const double pointer = secondsAt(std::clamp(mouse.x, originX, contentMaxX));
        const double minLength = 0.001;
        switch (drag.mode) {
            case Mode::Create: {
                const double a = snapToGrid(drag.pressSeconds), b = snapToGrid(pointer);
                drag.start = std::min(a, b);
                drag.end = std::max(a, b);
                break;
            }
            case Mode::Start:
                drag.start = std::max(0.0, std::min(snapToGrid(pointer), drag.originalEnd - minLength));
                drag.end = drag.originalEnd;
                break;
            case Mode::End:
                drag.start = drag.originalStart;
                drag.end = std::max(snapToGrid(pointer), drag.originalStart + minLength);
                break;
            case Mode::Move: {
                const double length = drag.originalEnd - drag.originalStart;
                drag.start = std::max(0.0, snapToGrid(drag.originalStart + (pointer - drag.pressSeconds)));
                drag.end = drag.start + length;
                break;
            }
            case Mode::None:
                break;
        }

        if (ImGui::IsKeyPressed(ImGuiKey_Escape)) {
            drag = {};
        } else if (!ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
            if (drag.moved && drag.end > drag.start) {
                // Drawing a region starts looping it; reshaping one leaves looping as it was.
                const bool wasLooping = transport.isLooping();
                transport.setLoop(drag.start, drag.end);
                if (drag.mode != Mode::Create && !wasLooping)
                    transport.setLooping(false);
            } else if (!drag.moved && drag.mode == Mode::Move) {
                timeline_.pendingLoopToggleAt = now + ImGui::GetIO().MouseDoubleClickTime;
            }
            drag = {};
        }
    }

    const bool previewing = drag.mode != Mode::None && drag.moved;
    const double start = previewing ? drag.start : savedStart;
    const double end = previewing ? drag.end : savedEnd;
    const bool on = previewing && drag.mode == Mode::Create ? true : transport.isLooping();

    const Mode cursorMode = drag.mode != Mode::None ? drag.mode : (inHeader && acceptsInput ? hoverMode : Mode::None);
    if (cursorMode == Mode::Start || cursorMode == Mode::End)
        ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeEW);
    else if (cursorMode == Mode::Move)
        ImGui::SetMouseCursor(drag.moved ? ImGuiMouseCursor_ResizeAll : ImGuiMouseCursor_Hand);

    if (end > start) {
        const float x0 = xOf(start), x1 = std::max(xOf(end), x0 + 1.0f);
        const float edgeThickness = 2.0f * context.uiScale;
        ImDrawList* header = ImGui::GetWindowDrawList();
        header->PushClipRect(ImVec2(originX, headerMinY), ImVec2(contentMaxX, headerMaxY), true);
        header->AddRectFilled(ImVec2(x0, bandTop), ImVec2(x1, headerMaxY), on ? kLoopBandColor : kLoopOffBandColor);
        const ImU32 edge = on ? kLoopEdgeColor : kLoopOffEdgeColor;
        header->AddLine(ImVec2(x0, headerMinY), ImVec2(x0, headerMaxY), edge,
            cursorMode == Mode::Start ? edgeThickness * 1.5f : edgeThickness);
        header->AddLine(ImVec2(x1, headerMinY), ImVec2(x1, headerMaxY), edge,
            cursorMode == Mode::End ? edgeThickness * 1.5f : edgeThickness);
        header->PopClipRect();

        if (on && lanesMaxY > headerMaxY) {
            ImDrawList* lanes = timelineSelectionDrawList();
            lanes->PushClipRect(ImVec2(originX, headerMaxY), ImVec2(contentMaxX, lanesMaxY), true);
            lanes->AddRectFilled(ImVec2(x0, headerMaxY), ImVec2(x1, lanesMaxY), kLoopLaneTintColor);
            lanes->AddLine(ImVec2(x0, headerMaxY), ImVec2(x0, lanesMaxY), kLoopLaneEdgeColor, 1.0f);
            lanes->AddLine(ImVec2(x1, headerMaxY), ImVec2(x1, lanesMaxY), kLoopLaneEdgeColor, 1.0f);
            lanes->PopClipRect();
        }
    }

    const auto range = std::format("{} - {}", axis_.formatPosition(start), axis_.formatPosition(end));
    if (previewing)
        ImGui::SetTooltip("Loop %s", range.c_str());
    else if (acceptsInput && inHeader && end > start) {
        if (hoverMode == Mode::Start)
            ImGui::SetTooltip("Loop start %s. Drag to move it.", axis_.formatPosition(start).c_str());
        else if (hoverMode == Mode::End)
            ImGui::SetTooltip("Loop end %s. Drag to move it.", axis_.formatPosition(end).c_str());
        else if (hoverMode == Mode::Move)
            ImGui::SetTooltip("Loop %s, %s. Click to turn looping %s; drag to move the region.",
                range.c_str(), on ? "on" : "off", on ? "off" : "on");
    }
}

void SequenceEditor::drawPlayheadIndicator(
    int32_t playheadFrame,
    float headerMinY,
    float headerMaxY,
    float lanesMaxY,
    float uiScale
) const {
    const float scale = timeline_.widget->GetScale();
    if (playheadFrame < 0 || scale <= 0.0f)
        return;

    // Use the padded child origin shared by the clips and the ruler.
    const auto& content = timeline_.widget->mContentAreaRect;
    const float left = content.Min.x + timeline_.style.LegendWidth;
    const float right = content.Max.x;
    const double offset = static_cast<double>(playheadFrame) - timeline_.widget->GetStartTimestamp();
    const float x = left + static_cast<float>(offset * scale);
    if (right <= left || x < left || x > right)
        return;

    const float headerHeight = headerMaxY - headerMinY;
    const float triangleHeight = std::min(headerHeight, std::max(6.0f, headerHeight * 0.75f));
    const float halfBaseWidth = std::clamp(triangleHeight * 0.35f, 4.0f, 12.0f);

    ImDrawList* drawList = ImGui::GetWindowDrawList();
    const float tipY = headerMinY + triangleHeight;
    drawPlayheadBar(drawList, x, {left, tipY}, {right, headerMaxY}, uiScale);
    drawPlayheadBar(timelineSelectionDrawList(), x, {left, headerMaxY},
                    {right, std::min(lanesMaxY, content.Max.y)}, uiScale);

    drawList->PushClipRect({left, headerMinY}, {right, headerMaxY}, true);
    const ImVec2 baseLeft(std::max(left, x - halfBaseWidth), headerMinY);
    const ImVec2 baseRight(std::min(right, x + halfBaseWidth), headerMinY);
    const ImVec2 tip(x, tipY);
    drawList->AddTriangleFilled(baseLeft, baseRight, tip, kPlayheadColor);
    drawList->AddTriangle(baseLeft, baseRight, tip, IM_COL32(0, 0, 0, 200), 1.0f);
    drawList->PopClipRect();
}

void SequenceEditor::pruneClipPreviewCache(SequenceEditorState& state) {
    std::unordered_set<int32_t> validIds;
    validIds.reserve(state.displayClips.size());
    for (const auto& clip : state.displayClips) {
        validIds.insert(clip.clipId);
    }

    for (auto it = state.clipPreviews.begin(); it != state.clipPreviews.end();) {
        if (validIds.find(it->first) == validIds.end()) {
            it = state.clipPreviews.erase(it);
        } else {
            ++it;
        }
    }
}

const uapmd::ClipData* SequenceEditor::findClipData(int32_t trackIndex, int32_t clipId) const {
    auto tracks = uapmd_app::AppModel::instance().getTimelineTracks();
    if (trackIndex < 0 || trackIndex >= static_cast<int32_t>(tracks.size())) {
        return nullptr;
    }
    auto* track = tracks[trackIndex];
    if (!track) {
        return nullptr;
    }
    return track->clipManager().getClip(clipId);
}

std::string SequenceEditor::buildClipSignature(int32_t trackIndex, const ClipRow& clip, const uapmd::ClipData* clipData) const {
    std::string sourcePath;
    if (clipData && !clipData->filepath.empty()) {
        sourcePath = clipData->filepath;
    } else {
        sourcePath = clip.filepath;
    }
    if (sourcePath.empty()) {
        sourcePath = clip.name;
    }

    const int64_t durationSamples = clipData ? clipData->durationSamples : 0;
    const int32_t sourceNodeId = clipData ? clipData->sourceNodeInstanceId : -1;
    uint64_t midiHash = 0;
    uint64_t warpHash = 0;
    if (clipData && clip.isMidiClip) {
        auto tracks = uapmd_app::AppModel::instance().getTimelineTracks();
        if (trackIndex >= 0 && trackIndex < static_cast<int32_t>(tracks.size()) && tracks[trackIndex]) {
            auto sourceNode = tracks[trackIndex]->getSourceNode(sourceNodeId);
            if (auto* midiSource = dynamic_cast<uapmd::MidiClipSourceNode*>(sourceNode.get()))
                midiHash = midiSourceFingerprint(*midiSource);
        }
    } else if (clipData) {
        warpHash = clipWarpFingerprint(*clipData);
    }
    const auto spanMilliseconds = static_cast<int64_t>(std::llround(
        (axis_.secondsFromFrame(static_cast<double>(clip.timelineEnd)) -
         axis_.secondsFromFrame(static_cast<double>(clip.timelineStart))) * 1000.0));
    return std::format("{}|{}|{}|{}|{}|{}|{}",
                       sourcePath,
                       clip.isMidiClip ? 'm' : 'a',
                       spanMilliseconds,
                       durationSamples,
                       sourceNodeId,
                       midiHash,
                       warpHash);
}

void SequenceEditor::applyPreviewTimeMapping(const ClipRow& clip, ClipPreview& preview,
                                           const uapmd::ClipData* clipData) const {
    // The node's box spans timelineStart..timelineEnd *frames*, so an instant inside the clip
    // belongs wherever the axis puts it -- which is not proportional to seconds once a tempo
    // curve is involved. Re-applied on every lookup rather than only on construction, because a
    // cached preview outlives both the axis mode and the clip's frame extent.
    const double spanFrames =
        std::max(1.0, static_cast<double>(clip.timelineEnd - clip.timelineStart));
    const double startSeconds = axis_.secondsFromFrame(static_cast<double>(clip.timelineStart));
    const int32_t startFrame = clip.timelineStart;
    const TimelineAxis* axis = &axis_;
    if (clip.isMidiClip && clipData && preview.rawMidiData) {
        // MIDI document seconds are an editing coordinate at the clip's fixed reference
        // tempo, not elapsed playback time. Recover beats before applying the master map,
        // just as MidiClipSourceNode does when scheduling the corresponding events.
        auto& app = uapmd_app::AppModel::instance();
        const auto* tempoMap = &app.masterTempoMap();
        const double sourceStartSeconds =
            static_cast<double>(clipData->position.samples - clipData->sourceOffsetSamples) /
            std::max(1.0, static_cast<double>(app.sampleRate()));
        const double sourceStartBeat = tempoMap->secondsToBeats(std::max(0.0, sourceStartSeconds));
        const double sourceBeatsPerSecond = std::max(1.0, preview.rawMidiData->clipTempo) / 60.0;
        preview.timeToFraction = [axis, tempoMap, sourceStartSeconds, sourceStartBeat,
                                  sourceBeatsPerSecond, startFrame, spanFrames](double seconds) {
            const double projectSeconds = tempoMap->hasTempoData()
                ? tempoMap->beatsToSeconds(sourceStartBeat + std::max(0.0, seconds) * sourceBeatsPerSecond)
                : sourceStartSeconds + std::max(0.0, seconds);
            const double frame = static_cast<double>(axis->frameFromSeconds(projectSeconds));
            return (frame - static_cast<double>(startFrame)) / spanFrames;
        };
        return;
    }
    preview.timeToFraction = [axis, startSeconds, startFrame, spanFrames](double seconds) {
        const double frame =
            static_cast<double>(axis->frameFromSeconds(startSeconds + std::max(0.0, seconds)));
        return (frame - static_cast<double>(startFrame)) / spanFrames;
    };
}

std::shared_ptr<ClipPreview> SequenceEditor::ensureClipPreview(
    int32_t trackIndex,
    const ClipRow& clip,
    SequenceEditorState& state
) {
    if (clip.customPreview) {
        applyPreviewTimeMapping(clip, *clip.customPreview);
        return clip.customPreview;
    }

    const auto* clipData = findClipData(trackIndex, clip.clipId);
    const auto signature = buildClipSignature(trackIndex, clip, clipData);
    auto existingIt = state.clipPreviews.find(clip.clipId);
    if (existingIt != state.clipPreviews.end() &&
        existingIt->second &&
        existingIt->second->signature == signature) {
        existingIt->second->displayName = clip.name;
        applyPreviewTimeMapping(clip, *existingIt->second, clipData);
        return existingIt->second;
    }

    // timelineStart/End are axis frames; a preview wants real seconds, and on the beats axis
    // those are not even proportional to each other.
    const double fallbackDurationSeconds = std::max(
        0.0,
        axis_.secondsFromFrame(static_cast<double>(clip.timelineEnd)) -
            axis_.secondsFromFrame(static_cast<double>(clip.timelineStart))
    );

    auto makeErrorPreview = [&](const std::string& message) {
        auto preview = std::make_shared<ClipPreview>();
        preview->isMidiClip = clip.isMidiClip;
        preview->hasError = true;
        preview->errorMessage = message;
        preview->clipDurationSeconds = fallbackDurationSeconds;
        return preview;
    };

    std::shared_ptr<ClipPreview> preview;
    if (clip.isMidiClip) {
        if (clipData) {
            preview = createMidiClipPreview(trackIndex, *clipData, fallbackDurationSeconds);
        } else {
            preview = makeErrorPreview("Clip data unavailable");
        }
    } else {
        std::string filepath = (clipData && !clipData->filepath.empty())
            ? clipData->filepath
            : clip.filepath;
        preview = createAudioClipPreview(filepath, fallbackDurationSeconds, clipData);
    }

    if (!preview) {
        preview = makeErrorPreview("Preview unavailable");
    }

    preview->signature = signature;
    preview->displayName = clip.name;
    applyPreviewTimeMapping(clip, *preview, clipData);
    state.clipPreviews[clip.clipId] = preview;
    return preview;
}

}
