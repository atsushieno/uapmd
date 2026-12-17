#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include <imgui.h>
#include <ImTimeline.h>

#include <uapmd-data/uapmd-data.hpp>
#include "ClipPreview.hpp"
#include "TimelineRangeSelection.hpp"
#include "TimelineClipSelection.hpp"
#include "TimelineNavigator.hpp"
#include "TimelineAxis.hpp"
#include "SnapDivisions.hpp"
#include "TimelineClipGrips.hpp"

namespace uapmd_app_gui {

class SequenceEditor {
public:
    ~SequenceEditor();

    struct ClipRow {
        int32_t clipId{-1};
        std::string referenceId;
        std::string trackReferenceId;
        std::string anchorReferenceId;
        std::string anchorOrigin;   // "Start" or "End"
        std::string position;       // Display string: "+2.5s"
        std::string name;           // User-editable clip name
        std::string filename;       // Actual file path
        std::string filepath;       // Full path for waveform/piano roll loading
        std::string mimeType;
        std::string duration;       // Display string: "5.2s" (only shown when End anchor)
        // Extent on ImTimeline's frame axis, as produced by TimelineAxis::frameFromSeconds.
        // What a frame means depends on the active axis mode, so these are recomputed whenever
        // the mode changes -- never reinterpreted in place.
        int32_t timelineStart = 0;
        int32_t timelineEnd = 0;
        bool isMidiClip = false;
        bool isMasterTrack = false;
        std::shared_ptr<ClipPreview> customPreview;
    };

    struct RenderContext {
        uapmd::ProjectDocument* document{};
        TimelineClipActions clipActions;
        std::function<void(int32_t trackIndex)> refreshClips;
        std::function<void(int32_t trackIndex, const std::string& filepath)> addClip;
        std::function<void(int32_t trackIndex, const std::string& filepath, double positionSeconds)> addClipAtPosition;
        std::function<void(int32_t trackIndex, double positionSeconds)> addEmptyAudioClip;
        std::function<void(int32_t trackIndex, double positionSeconds)> addAudioClip;
        std::function<void(int32_t trackIndex, double positionSeconds)> addSmfClip;
        std::function<void(int32_t trackIndex)> addSmf2Clip;
        std::function<void(int32_t trackIndex, double positionSeconds)> addBlankMidiClipAtPosition;
        std::function<void(int32_t trackIndex, double startSeconds, double endSeconds)> addBlankMidiClipInRange;
        std::function<void(int32_t trackIndex, double startSeconds, double endSeconds)> addEmptyAudioClipInRange;
        std::function<void(int32_t trackIndex, int32_t clipId)> removeClip;
        std::function<void(int32_t trackIndex, int32_t clipId)> selectMidiClip;
        std::function<bool(int32_t trackIndex, int32_t clipId)> clipEnabled;
        std::function<void(int32_t trackIndex, int32_t clipId, bool enabled)> setClipEnabled;
        std::function<void(int32_t trackIndex)> clearAllClips;
        std::function<void(int32_t trackIndex, int32_t clipId, const std::string& anchorReferenceId, const std::string& origin, const std::string& position)> updateClip;
        std::function<void(int32_t trackIndex, int32_t clipId, const std::string& name)> updateClipName;
        std::function<void(int32_t trackIndex, int32_t clipId)> changeClipFile;
        std::function<void(int32_t trackIndex, int32_t clipId, double seconds)> moveClipAbsolute;
        // The clip grips' resizes: the end by a new length, the start by how far it moves
        // (ProjectCommands::trimClipStart, which keeps the content where it is).
        std::function<void(int32_t trackIndex, int32_t clipId, int64_t durationSamples)> resizeClip;
        std::function<void(int32_t trackIndex, int32_t clipId, int64_t deltaSamples)> trimClipStart;
        std::function<void(int32_t trackIndex, int32_t clipId)> showMidiClipDump;
        std::function<void(int32_t trackIndex, int32_t clipId)> showAudioClipEvents;
        std::function<void(int32_t trackIndex, int32_t clipId)> showPianoRoll;
        std::function<void(int32_t trackIndex, int32_t clipId)> showStepSequencer;
        // Renders whatever addin-contributed commands apply to this clip, as
        // menu items, directly into the open context menu. Unset when nothing
        // can contribute.
        std::function<void(int32_t trackIndex, int32_t clipId, bool isMidiClip, bool isMasterTrack)> renderClipCommands;
        std::function<void()> showMasterTrackDump;
        std::function<void(const std::string& windowId, ImVec2 defaultBaseSize)> setNextChildWindowSize;
        std::function<void(const std::string& windowId)> updateChildWindowSizeState;
        std::function<void(int32_t trackIndex, const ImRect& legendArea)> renderLegendContent;
        float uiScale = 1.0f;
        float legendWidth = 0.0f; // required legend pixel width; computed by caller
        float legendHeight = 0.0f;
    };

    // The axis owns everything that differs between the seconds and beats views: the
    // seconds<->frame mapping, the zoom range, and the ruler/grid. Switching modes through it
    // is a display change; the caller still has to re-push clip rows, because their frame
    // extents were computed under the outgoing mapping.
    TimelineAxis& axis() { return axis_; }
    const TimelineAxis& axis() const { return axis_; }
    void setAxisMode(TimelineAxisMode mode);
    // The division a dragged clip's start snaps to, as the piano roll's Snap combo; the
    // combo sits in the timeline toolbar. Holding Alt while dropping places freely.
    void renderSnapCombo(const RenderContext& context);
    void renderFollowPlayheadButton();

    void showWindow(int32_t trackIndex);
    void hideWindow(int32_t trackIndex);
    bool isVisible(int32_t trackIndex) const;
    void refreshClips(int32_t trackIndex, const std::vector<ClipRow>& clips);
    void render(const RenderContext& context);
    void removeStaleWindows(int32_t maxValidTrackIndex);
    void invalidateTimeline();
    void reset();

    // Navigation row (zoom slider + position controller); lives in the always-visible toolbar,
    // so it renders separately from (and typically before) renderTimeline.
    // barStartScreenX anchors the controller's left edge to the track content column.
    void renderNavigator(const RenderContext& context, float barStartScreenX);
    void renderTimeline(const RenderContext& context);

    // Sets the opening scale to show spanSeconds across visibleWidthPixels. Takes seconds
    // in both modes; the axis converts them to the active ruler's frame domain.
    void fitToSpan(double spanSeconds, float visibleWidthPixels);
    // Clip-area width in pixels, cached from the most recent render (0 before any render).
    float lastVisibleWidth() const { return timeline_.lastVisibleWidthPixels; }

private:
    struct SequenceEditorState {
        SequenceEditorState() = default;
        SequenceEditorState(const SequenceEditorState&) = delete;
        SequenceEditorState& operator=(const SequenceEditorState&) = delete;
        SequenceEditorState(SequenceEditorState&&) noexcept = default;
        SequenceEditorState& operator=(SequenceEditorState&&) noexcept = default;
        ~SequenceEditorState() = default;
        bool visible = false;
        std::vector<char> pathDraft;
        ImVec4 colorDraft;
        double orderDraft{0.0};
        double orderMin{0.0};
        double orderMax{1.0};
        bool editingOrder{false};
        std::vector<ClipRow> displayClips;
        int32_t selectedClipId = -1;
        int32_t contextMenuClipId = -1;
        double requestedAddPosition = -1.0;
        double requestedRangeStart = -1.0;
        double requestedRangeEnd = -1.0;
        std::unordered_map<int32_t, std::shared_ptr<ClipPreview>> clipPreviews;
    };
    std::unordered_map<int32_t, SequenceEditorState> windows_;

    struct NodeClipRef { int32_t trackIndex; int32_t clipId; };
    struct TimelineState {
        std::unique_ptr<ImTimeline::Timeline> widget;
        ImTimelineStyle style{};
        bool dirty = true;
        std::unordered_map<NodeID, NodeClipRef> nodeToClip;
        // A grip drag in progress. ImTimeline never sees a press that starts in the clip
        // lanes, so this is the only way a clip moves or resizes on the timeline.
        struct GripDrag {
            bool active = false;
            int32_t trackIndex = -1;
            int32_t clipId = -1;
            GripAction action = GripAction::Move;
            float pressX = 0.0f;
            float edgeX = 0.0f;          // the dragged edge (the start, for a move) at the press
            ClipExtentSeconds original{0.0, 0.0};
            double earliestStart = 0.0;  // how far a start resize may reach
            double minLength = 0.0;
        } gripDrag;
        std::vector<int32_t> sectionToTrack; // section index -> track index
        float laneHeight = 0.0f;
        float sectionsHeight = 0.0f;
        RangeSelectionDrag rangeDrag;
        TimelineClipMarquee marquee;
        TimelineLongPress longPress;
        bool hasExplicitZoom = false;  // once true, rebuildTimeline stops resetting scale
        float keptScale = -1.0f;  // explicit zoom held across reset(), which drops the Timeline
        float lastVisibleWidthPixels = 0.0f;  // clip-area width, cached from the previous frame
        // A press on the ruler: drawing a new loop region, moving one of its edges, or moving it whole.
        struct LoopDrag {
            enum class Mode { None, Create, Start, End, Move };
            Mode mode = Mode::None;
            float pressX = 0.0f;
            double pressSeconds = 0.0;
            double originalStart = 0.0;
            double originalEnd = 0.0;
            double start = 0.0;  // the region the drag proposes
            double end = 0.0;
            bool moved = false;
        } loopDrag;
        // A click on the loop band toggles it once the double-click time passes, so a double-click only jumps.
        double pendingLoopToggleAt = -1.0;
        bool hasPendingFit = false;  // fitToSpan was called before any width was known yet
        double pendingFitSpanSeconds = 0.0;
    };
    TimelineState timeline_;
    TimelineAxis axis_;
    int snapIndex_{kDefaultSnapIndex};
    bool follow_playhead_ = false;

    // seconds snapped to the Snap division, or as it is with Free or while Alt is held.
    double snapToGrid(double seconds) const;
    // Draws every clip's grips and runs a grip drag. True while a grip owns the gesture, so
    // the marquee and range selection leave it alone.
    bool renderClipGrips(const RenderContext& context, const std::vector<TimelineClipHitBox>& boxes,
                         ImVec2 areaMin, ImVec2 areaMax, bool acceptsInput);

    void renderWindow(int32_t trackIndex, SequenceEditorState& state, const RenderContext& context);
    void renderTrackProperties(int32_t trackIndex, SequenceEditorState& state, const RenderContext& context);
    uapmd::TrackProperties trackProperties(int32_t trackIndex, const RenderContext& context) const;
    std::vector<int32_t> sortedTrackIndices(const RenderContext& context) const;
    void renderClipTable(int32_t trackIndex, SequenceEditorState& state, const RenderContext& context, float availableHeight);
    void rebuildTimelineIfNeeded(const RenderContext& context);
    void rebuildTimeline(const RenderContext& context, float laneHeight);
    void pageToPlayhead(int32_t playheadFrame);
    void drawRuler(const RenderContext& context, float clipAreaMinX, float clipAreaMinY,
                   float clipAreaMaxX, float clipAreaMaxY, float headerMinY) const;
    void renderClipRow(int32_t trackIndex, const ClipRow& clip, const RenderContext& context);
    bool renderAnchorCombo(int32_t trackIndex, const ClipRow& clip, const RenderContext& context);
    bool renderOriginCombo(int32_t trackIndex, const ClipRow& clip, const RenderContext& context);
    bool renderPositionInput(int32_t trackIndex, const ClipRow& clip, const RenderContext& context);
    bool renderNameInput(int32_t trackIndex, const ClipRow& clip, const RenderContext& context);
    struct AnchorOption {
        int32_t trackIndex{-1};
        std::string clipReferenceId;
        std::string label;
    };

    std::vector<AnchorOption> getAnchorOptions(int32_t trackIndex, int32_t currentClipId) const;
    // Draws the transport loop region on the ruler and over the lanes, and runs the ruler's loop gestures.
    void renderLoopRegion(const RenderContext& context, float headerMinY, float headerMaxY,
                          float lanesMaxY, float contentMaxX, bool acceptsInput);
    void drawPlayheadIndicator(
        int32_t playheadFrame,
        float headerMinY,
        float headerMaxY,
        float lanesMaxY,
        float uiScale
    ) const;
    void drawRangeSelectionOverlay(
        float clipAreaMinX,
        float scale,
        float startFrame,
        float sectionTopY,
        float sectionHeight
    ) const;
    void pruneClipPreviewCache(SequenceEditorState& state);
    void applyPreviewTimeMapping(const ClipRow& clip, ClipPreview& preview,
                                const uapmd::ClipData* clipData = nullptr) const;
    std::shared_ptr<ClipPreview> ensureClipPreview(int32_t trackIndex, const ClipRow& clip, SequenceEditorState& state);
    std::string buildClipSignature(int32_t trackIndex, const ClipRow& clip, const uapmd::ClipData* clipData) const;
    const uapmd::ClipData* findClipData(int32_t trackIndex, int32_t clipId) const;
};

}
