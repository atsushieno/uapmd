#pragma once

#include <algorithm>
#include <cfloat>
#include <utility>
#include <imgui.h>

#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif

namespace remidy_imgui {

enum class ThemeMode {
	Dark,
	Light
};

struct MetalTheme {
	ImVec4 default_text{1.0f, 1.0f, 1.0f, 1.0f};
	ImVec4 light_text{1.0f, 1.0f, 1.0f, 1.0f};
	ImVec4 dark_text{0.1f, 0.1f, 0.12f, 1.0f};
	ImVec4 highlight{1.0f, 1.0f, 1.0f, 0.45f};
	ImVec4 inner_shadow{0.0f, 0.0f, 0.0f, 0.25f};
	ImVec4 drop_shadow{0.0f, 0.0f, 0.0f, 0.6f};
	float border_shade{-0.5f};
	float top_shade{0.38f};
	ImVec4 accent{0.549f, 0.302f, 0.749f, 1.0f};
	ImVec4 accent_hovered{0.600f, 0.400f, 0.851f, 1.0f};
};

inline MetalTheme& metalTheme()
{
	static MetalTheme theme;
	return theme;
}

// Positive amount blends toward white, negative toward black; alpha is kept.
inline ImVec4 shadeColor(const ImVec4& c, float amount)
{
	if (amount >= 0.0f)
		return ImVec4(c.x + (1.0f - c.x) * amount, c.y + (1.0f - c.y) * amount, c.z + (1.0f - c.z) * amount, c.w);
	const float k = 1.0f + amount;
	return ImVec4(c.x * k, c.y * k, c.z * k, c.w);
}

inline void fillVerticalGradient(ImDrawList* drawList, ImVec2 min, ImVec2 max, const ImVec4& top, const ImVec4& bottom, float rounding, ImDrawFlags flags)
{
	const float height = max.y - min.y;
	if (height <= 0.0f)
		return;
	const int vtxStart = drawList->VtxBuffer.Size;
	drawList->AddRectFilled(min, max, ImGui::GetColorU32(top), rounding, flags);
	for (int i = vtxStart; i < drawList->VtxBuffer.Size; i++) {
		ImDrawVert& v = drawList->VtxBuffer[i];
		const float f = std::clamp((v.pos.y - min.y) / height, 0.0f, 1.0f);
		const ImVec4 c(top.x + (bottom.x - top.x) * f, top.y + (bottom.y - top.y) * f, top.z + (bottom.z - top.z) * f, 1.0f);
		v.col = (ImGui::ColorConvertFloat4ToU32(c) & ~IM_COL32_A_MASK) | (v.col & IM_COL32_A_MASK);
	}
}

inline bool sameColor(const ImVec4& a, const ImVec4& b)
{
	return a.x == b.x && a.y == b.y && a.z == b.z && a.w == b.w;
}

// Drop-in replacement for ImGui::Button that renders an anodized-metal face honoring pushed button colors.
inline bool metalButton(const char* label, const ImVec2& size = ImVec2(0, 0))
{
	const ImGuiStyle& style = ImGui::GetStyle();
	const ImVec4 base = style.Colors[ImGuiCol_Button];
	if (base.w <= 0.0f)
		return ImGui::Button(label, size);
	const ImVec4 hoveredColor = style.Colors[ImGuiCol_ButtonHovered];
	const ImVec4 activeColor = style.Colors[ImGuiCol_ButtonActive];
	const MetalTheme& theme = metalTheme();

	const float luminance = 0.299f * base.x + 0.587f * base.y + 0.114f * base.z;
	const bool overrideText = sameColor(style.Colors[ImGuiCol_Text], theme.default_text);
	const ImGuiID id = ImGui::GetID(label);

	ImDrawList* drawList = ImGui::GetWindowDrawList();
	static ImDrawListSplitter splitter;
	splitter.Split(drawList, 2);
	splitter.SetCurrentChannel(drawList, 1);

	const ImVec4 transparent(0.0f, 0.0f, 0.0f, 0.0f);
	ImGui::PushStyleColor(ImGuiCol_Button, transparent);
	ImGui::PushStyleColor(ImGuiCol_ButtonHovered, transparent);
	ImGui::PushStyleColor(ImGuiCol_ButtonActive, transparent);
	ImGui::PushStyleColor(ImGuiCol_Border, shadeColor(base, theme.border_shade));
	ImGui::PushStyleColor(ImGuiCol_BorderShadow, transparent);
	if (overrideText)
		ImGui::PushStyleColor(ImGuiCol_Text, luminance > 0.6f ? theme.dark_text : theme.light_text);
	const bool pressed = ImGui::Button(label, size);
	ImGui::PopStyleColor(overrideText ? 6 : 5);

	if (ImGui::GetItemID() == id && ImGui::IsItemVisible()) {
		const bool hovered = ImGui::IsItemHovered();
		const bool held = ImGui::IsItemActive();
		const ImVec4& c = (held && hovered) ? activeColor : hovered ? hoveredColor : base;
		const ImVec2 min = ImGui::GetItemRectMin();
		const ImVec2 max = ImGui::GetItemRectMax();
		const ImVec2 mid(max.x, (min.y + max.y) * 0.5f);
		const float rounding = style.FrameRounding;
		const float lineLeft = min.x + std::max(rounding, 1.0f);
		const float lineRight = max.x - std::max(rounding, 1.0f);

		splitter.SetCurrentChannel(drawList, 0);
		drawList->AddRectFilled(ImVec2(min.x, min.y + 1.0f), ImVec2(max.x, max.y + 1.0f), ImGui::GetColorU32(theme.drop_shadow), rounding);
		if (held && hovered) {
			fillVerticalGradient(drawList, min, mid, shadeColor(c, -0.25f), shadeColor(c, -0.1f), rounding, ImDrawFlags_RoundCornersTop);
			fillVerticalGradient(drawList, ImVec2(min.x, mid.y), max, shadeColor(c, -0.1f), c, rounding, ImDrawFlags_RoundCornersBottom);
			drawList->AddLine(ImVec2(lineLeft, min.y + 1.5f), ImVec2(lineRight, min.y + 1.5f), ImGui::GetColorU32(theme.inner_shadow), 2.0f);
		} else {
			fillVerticalGradient(drawList, min, mid, shadeColor(c, theme.top_shade), c, rounding, ImDrawFlags_RoundCornersTop);
			fillVerticalGradient(drawList, ImVec2(min.x, mid.y), max, shadeColor(c, -0.12f), shadeColor(c, 0.04f), rounding, ImDrawFlags_RoundCornersBottom);
			drawList->AddLine(ImVec2(lineLeft, min.y + 1.0f), ImVec2(lineRight, min.y + 1.0f), ImGui::GetColorU32(theme.highlight));
			drawList->AddLine(ImVec2(lineLeft, max.y - 1.5f), ImVec2(lineRight, max.y - 1.5f), ImGui::GetColorU32(theme.inner_shadow));
		}
	}
	splitter.Merge(drawList);
	return pressed;
}

// Re-shades vertices emitted since vtxStart whose RGB matches either target as a metal face, optionally recoloring text-colored glyphs on it.
inline void shadeMetalVertices(ImDrawList* drawList, int vtxStart, ImU32 targetA, ImU32 targetB, float rounding, const ImVec4* glyphColor = nullptr)
{
	constexpr ImU32 rgbMask = ~IM_COL32_A_MASK;
	const ImU32 rgbA = targetA & rgbMask;
	const ImU32 rgbB = targetB & rgbMask;
	auto matches = [&](ImU32 col) { return (col & rgbMask) == rgbA || (col & rgbMask) == rgbB; };

	ImVec2 min(FLT_MAX, FLT_MAX);
	ImVec2 max(-FLT_MAX, -FLT_MAX);
	for (int i = vtxStart; i < drawList->VtxBuffer.Size; i++) {
		const ImDrawVert& v = drawList->VtxBuffer[i];
		if (!matches(v.col))
			continue;
		min = ImVec2(std::min(min.x, v.pos.x), std::min(min.y, v.pos.y));
		max = ImVec2(std::max(max.x, v.pos.x), std::max(max.y, v.pos.y));
	}
	const float height = max.y - min.y;
	if (min.x > max.x || height <= 0.0f)
		return;

	const ImU32 textRgb = ImGui::GetColorU32(ImGuiCol_Text) & rgbMask;
	for (int i = vtxStart; i < drawList->VtxBuffer.Size; i++) {
		ImDrawVert& v = drawList->VtxBuffer[i];
		const ImU32 alpha = v.col & IM_COL32_A_MASK;
		if (matches(v.col)) {
			const ImVec4 base = ImGui::ColorConvertU32ToFloat4(v.col);
			const ImVec4 top = shadeColor(base, metalTheme().top_shade);
			const ImVec4 bottom = shadeColor(base, -0.15f);
			const float f = std::clamp((v.pos.y - min.y) / height, 0.0f, 1.0f);
			const ImVec4 c(top.x + (bottom.x - top.x) * f, top.y + (bottom.y - top.y) * f, top.z + (bottom.z - top.z) * f, 1.0f);
			v.col = (ImGui::ColorConvertFloat4ToU32(c) & rgbMask) | alpha;
		} else if (glyphColor && (v.col & rgbMask) == textRgb && v.pos.x >= min.x && v.pos.x <= max.x && v.pos.y >= min.y && v.pos.y <= max.y) {
			v.col = (ImGui::ColorConvertFloat4ToU32(*glyphColor) & rgbMask) | alpha;
		}
	}

	const float inset = std::max(rounding, 1.0f);
	if (max.x - min.x > inset * 2.0f)
		drawList->AddLine(ImVec2(min.x + inset, min.y + 1.0f), ImVec2(max.x - inset, min.y + 1.0f), ImGui::GetColorU32(metalTheme().highlight));
}

// Shades the parts drawn in the given style colors by the widget called within this scope.
class MetalShadeScope {
public:
	MetalShadeScope(ImGuiCol colA, ImGuiCol colB, float rounding, bool recolorGlyphs = false)
		: draw_list_(ImGui::GetWindowDrawList()),
		  vtx_start_(draw_list_->VtxBuffer.Size),
		  target_a_(ImGui::GetColorU32(colA)),
		  target_b_(ImGui::GetColorU32(colB)),
		  rounding_(rounding),
		  recolor_glyphs_(recolorGlyphs) {}
	~MetalShadeScope()
	{
		shadeMetalVertices(draw_list_, vtx_start_, target_a_, target_b_, rounding_, recolor_glyphs_ ? &metalTheme().light_text : nullptr);
	}
	MetalShadeScope(const MetalShadeScope&) = delete;
	MetalShadeScope& operator=(const MetalShadeScope&) = delete;

private:
	ImDrawList* draw_list_;
	int vtx_start_;
	ImU32 target_a_;
	ImU32 target_b_;
	float rounding_;
	bool recolor_glyphs_;
};

// Pushes button colors onto the frame so a checked box or selected radio renders as a lit metal face.
class MetalToggleFace {
public:
	explicit MetalToggleFace(bool on) : on_(on)
	{
		if (!on_)
			return;
		const ImVec4 base = metalTheme().accent;
		ImGui::PushStyleColor(ImGuiCol_FrameBg, base);
		ImGui::PushStyleColor(ImGuiCol_CheckboxSelectedBg, base);
		ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, metalTheme().accent_hovered);
		ImGui::PushStyleColor(ImGuiCol_FrameBgActive, metalTheme().accent_hovered);
		ImGui::PushStyleColor(ImGuiCol_CheckMark, metalTheme().light_text);
		ImGui::PushStyleColor(ImGuiCol_Border, shadeColor(base, metalTheme().border_shade));
		draw_list_ = ImGui::GetWindowDrawList();
		vtx_start_ = draw_list_->VtxBuffer.Size;
	}
	~MetalToggleFace()
	{
		if (!on_)
			return;
		const ImU32 normal = ImGui::GetColorU32(ImGuiCol_FrameBg);
		const ImU32 hovered = ImGui::GetColorU32(ImGuiCol_FrameBgHovered);
		ImGui::PopStyleColor(6);
		shadeMetalVertices(draw_list_, vtx_start_, normal, hovered, ImGui::GetStyle().FrameRounding);
	}
	MetalToggleFace(const MetalToggleFace&) = delete;
	MetalToggleFace& operator=(const MetalToggleFace&) = delete;

private:
	bool on_;
	ImDrawList* draw_list_{};
	int vtx_start_{};
};

inline bool metalCheckbox(const char* label, bool* v)
{
	MetalToggleFace face(*v);
	return ImGui::Checkbox(label, v);
}

inline bool metalRadioButton(const char* label, bool active)
{
	MetalToggleFace face(active);
	return ImGui::RadioButton(label, active);
}

inline bool metalRadioButton(const char* label, int* v, int vButton)
{
	const bool pressed = metalRadioButton(label, *v == vButton);
	if (pressed)
		*v = vButton;
	return pressed;
}

inline bool metalBeginCombo(const char* label, const char* previewValue, ImGuiComboFlags flags = 0)
{
	MetalShadeScope shade(ImGuiCol_Button, ImGuiCol_ButtonHovered, ImGui::GetStyle().FrameRounding, true);
	return ImGui::BeginCombo(label, previewValue, flags);
}

template <typename... Args>
inline bool metalCombo(Args&&... args)
{
	MetalShadeScope shade(ImGuiCol_Button, ImGuiCol_ButtonHovered, ImGui::GetStyle().FrameRounding, true);
	return ImGui::Combo(std::forward<Args>(args)...);
}

template <typename... Args>
inline bool metalSliderFloat(Args&&... args)
{
	MetalShadeScope shade(ImGuiCol_SliderGrab, ImGuiCol_SliderGrabActive, ImGui::GetStyle().GrabRounding);
	return ImGui::SliderFloat(std::forward<Args>(args)...);
}

template <typename... Args>
inline bool metalSliderInt(Args&&... args)
{
	MetalShadeScope shade(ImGuiCol_SliderGrab, ImGuiCol_SliderGrabActive, ImGui::GetStyle().GrabRounding);
	return ImGui::SliderInt(std::forward<Args>(args)...);
}

template <typename... Args>
inline bool metalVSliderFloat(Args&&... args)
{
	MetalShadeScope shade(ImGuiCol_SliderGrab, ImGuiCol_SliderGrabActive, ImGui::GetStyle().GrabRounding);
	return ImGui::VSliderFloat(std::forward<Args>(args)...);
}

inline void metalProgressBar(float fraction, const ImVec2& size = ImVec2(-FLT_MIN, 0), const char* overlay = nullptr)
{
	MetalShadeScope shade(ImGuiCol_PlotHistogram, ImGuiCol_PlotHistogram, ImGui::GetStyle().FrameRounding);
	ImGui::ProgressBar(fraction, size, overlay);
}

inline void SetupImGuiStyle(ThemeMode mode = ThemeMode::Dark)
{
	ImGuiStyle& style = ImGui::GetStyle();

	style.Alpha = 1.0f;
	style.DisabledAlpha = 0.5f;
	style.WindowPadding = ImVec2(11.7f, 6.0f);
	style.WindowRounding = 3.3f;
	style.WindowBorderSize = 1.0f; // modified; make it visible
	style.WindowMinSize = ImVec2(20.0f, 20.0f);
	style.WindowTitleAlign = ImVec2(0.0f, 0.5f);
	style.WindowMenuButtonPosition = ImGuiDir_Left;
	style.ChildRounding = 0.0f;
	style.ChildBorderSize = 1.0f;
	style.PopupRounding = 0.0f;
	style.PopupBorderSize = 1.0f;
	style.FramePadding = ImVec2(20.0f, 9.9f);
	style.FrameRounding = 4.0f;
	style.FrameBorderSize = 1.0f; // modified; make it visible
	style.ItemSpacing = ImVec2(8.0f, 4.0f);
	style.ItemInnerSpacing = ImVec2(4.0f, 4.0f);
	style.CellPadding = ImVec2(4.0f, 2.0f);
	style.IndentSpacing = 21.0f;
	style.ColumnsMinSpacing = 6.0f;
#if defined(__ANDROID__)
	style.ScrollbarSize = 32.0f; // wide enough to be grabbed by touch
#else
	style.ScrollbarSize = 14.0f;
#endif
#if defined(__ANDROID__) || (defined(__APPLE__) && TARGET_OS_IPHONE)
	style.TouchExtraPadding = ImVec2(8.0f, 8.0f); // makes small widgets such as titlebar close buttons touchable
#endif
	style.ScrollbarRounding = 9.0f;
	style.GrabMinSize = 10.0f;
	style.GrabRounding = 3.0f;
	style.TabRounding = 4.0f;
	style.TabBorderSize = 0.0f;
	style.TabCloseButtonMinWidthSelected = 0.0f;
	style.TabCloseButtonMinWidthUnselected = 0.0f;
	style.ColorButtonPosition = ImGuiDir_Right;
	style.ButtonTextAlign = ImVec2(0.5f, 0.5f);
	style.SelectableTextAlign = ImVec2(0.0f, 0.0f);

	// Color scheme based on theme mode
	if (mode == ThemeMode::Dark) {
		style.Colors[ImGuiCol_Text] = ImVec4(1.0f, 1.0f, 1.0f, 1.0f);
		style.Colors[ImGuiCol_TextDisabled] = ImVec4(0.58431375f, 0.59607846f, 0.6156863f, 1.0f);
		style.Colors[ImGuiCol_WindowBg] = ImVec4(0.0627451f, 0.06666667f, 0.08627451f, 1.0f);
		style.Colors[ImGuiCol_ChildBg] = ImVec4(0.043137256f, 0.047058824f, 0.05882353f, 1.0f);
		style.Colors[ImGuiCol_PopupBg] = ImVec4(0.043137256f, 0.047058824f, 0.05882353f, 1.0f);
		style.Colors[ImGuiCol_Border] = ImVec4(0.3f, 0.3f, 0.3f, 1.0f);
		style.Colors[ImGuiCol_BorderShadow] = ImVec4(1.0f, 1.0f, 1.0f, 0.06f);
		style.Colors[ImGuiCol_FrameBg] = ImVec4(0.11f, 0.11f, 0.155f, 1.0f);
	} else {
		// Light theme colors
		style.Colors[ImGuiCol_Text] = ImVec4(0.1f, 0.1f, 0.1f, 1.0f);
		style.Colors[ImGuiCol_TextDisabled] = ImVec4(0.6f, 0.6f, 0.6f, 1.0f);
		style.Colors[ImGuiCol_WindowBg] = ImVec4(0.87f, 0.87f, 0.90f, 1.0f);
		style.Colors[ImGuiCol_ChildBg] = ImVec4(0.92f, 0.92f, 0.94f, 1.0f);
		style.Colors[ImGuiCol_PopupBg] = ImVec4(0.95f, 0.95f, 0.97f, 1.0f);
		style.Colors[ImGuiCol_Border] = ImVec4(0.74f, 0.74f, 0.79f, 1.0f);
		style.Colors[ImGuiCol_BorderShadow] = ImVec4(1.0f, 1.0f, 1.0f, 0.7f);
		style.Colors[ImGuiCol_FrameBg] = ImVec4(0.80f, 0.79f, 0.84f, 1.0f);
	}
	if (mode == ThemeMode::Dark) {
		style.Colors[ImGuiCol_FrameBgHovered] = ImVec4(0.14f, 0.135f, 0.195f, 1.0f);
		style.Colors[ImGuiCol_FrameBgActive] = ImVec4(0.16f, 0.15f, 0.22f, 1.0f);
		style.Colors[ImGuiCol_TitleBg] = ImVec4(0.15f, 0.15f, 0.18f, 1.0f);
		style.Colors[ImGuiCol_TitleBgActive] = ImVec4(0.549f, 0.302f, 0.749f, 1.0f);
		style.Colors[ImGuiCol_TitleBgCollapsed] = ImVec4(0.15f, 0.15f, 0.18f, 1.0f);
		style.Colors[ImGuiCol_MenuBarBg] = ImVec4(0.043137256f, 0.047058824f, 0.05882353f, 1.0f);
		style.Colors[ImGuiCol_ScrollbarBg] = ImVec4(0.043137256f, 0.047058824f, 0.05882353f, 1.0f);
		style.Colors[ImGuiCol_ScrollbarGrab] = ImVec4(0.10980392f, 0.11372549f, 0.13333334f, 1.0f);
		style.Colors[ImGuiCol_ScrollbarGrabHovered] = ImVec4(0.14509805f, 0.14901961f, 0.18431373f, 1.0f);
		style.Colors[ImGuiCol_ScrollbarGrabActive] = ImVec4(0.4862745f, 0.4862745f, 0.4862745f, 1.0f);
		style.Colors[ImGuiCol_CheckMark] = ImVec4(1.0f, 1.0f, 1.0f, 1.0f);
		style.Colors[ImGuiCol_SliderGrab] = ImVec4(0.549f, 0.302f, 0.749f, 1.0f);
		style.Colors[ImGuiCol_SliderGrabActive] = ImVec4(0.647f, 0.349f, 0.902f, 1.0f);
	} else {
		style.Colors[ImGuiCol_FrameBgHovered] = ImVec4(0.83f, 0.82f, 0.87f, 1.0f);
		style.Colors[ImGuiCol_FrameBgActive] = ImVec4(0.85f, 0.84f, 0.89f, 1.0f);
		style.Colors[ImGuiCol_TitleBg] = ImVec4(0.88f, 0.88f, 0.90f, 1.0f);
		style.Colors[ImGuiCol_TitleBgActive] = ImVec4(0.647f, 0.349f, 0.902f, 1.0f);
		style.Colors[ImGuiCol_TitleBgCollapsed] = ImVec4(0.88f, 0.88f, 0.90f, 1.0f);
		style.Colors[ImGuiCol_MenuBarBg] = ImVec4(0.93f, 0.93f, 0.95f, 1.0f);
		style.Colors[ImGuiCol_ScrollbarBg] = ImVec4(0.93f, 0.93f, 0.95f, 1.0f);
		style.Colors[ImGuiCol_ScrollbarGrab] = ImVec4(0.75f, 0.75f, 0.78f, 1.0f);
		style.Colors[ImGuiCol_ScrollbarGrabHovered] = ImVec4(0.65f, 0.65f, 0.70f, 1.0f);
		style.Colors[ImGuiCol_ScrollbarGrabActive] = ImVec4(0.55f, 0.55f, 0.60f, 1.0f);
		style.Colors[ImGuiCol_CheckMark] = ImVec4(0.549f, 0.302f, 0.749f, 1.0f);
		style.Colors[ImGuiCol_SliderGrab] = ImVec4(0.549f, 0.302f, 0.749f, 1.0f);
		style.Colors[ImGuiCol_SliderGrabActive] = ImVec4(0.647f, 0.349f, 0.902f, 1.0f);
	}
	if (mode == ThemeMode::Dark) {
		style.Colors[ImGuiCol_Button] = ImVec4(0.356f, 0.257f, 0.455f, 1.0f);
		style.Colors[ImGuiCol_ButtonHovered] = ImVec4(0.420f, 0.272f, 0.553f, 1.0f);
		style.Colors[ImGuiCol_ButtonActive] = ImVec4(0.647f, 0.349f, 0.902f, 1.0f);
		style.Colors[ImGuiCol_Header] = ImVec4(0.647f, 0.349f, 0.902f, 0.31f);
		style.Colors[ImGuiCol_HeaderHovered] = ImVec4(0.647f, 0.349f, 0.902f, 0.55f);
		style.Colors[ImGuiCol_HeaderActive] = ImVec4(0.647f, 0.349f, 0.902f, 1.0f);
		style.Colors[ImGuiCol_Separator] = ImVec4(0.3882353f, 0.3882353f, 0.3882353f, 0.62f);
		style.Colors[ImGuiCol_SeparatorHovered] = ImVec4(0.549f, 0.302f, 0.749f, 0.78f);
		style.Colors[ImGuiCol_SeparatorActive] = ImVec4(0.549f, 0.302f, 0.749f, 1.0f);
		style.Colors[ImGuiCol_ResizeGrip] = ImVec4(0.34901962f, 0.34901962f, 0.34901962f, 0.17f);
		style.Colors[ImGuiCol_ResizeGripHovered] = ImVec4(0.647f, 0.349f, 0.902f, 1.0f);
		style.Colors[ImGuiCol_ResizeGripActive] = ImVec4(0.647f, 0.349f, 0.902f, 0.95f);
	} else {
		style.Colors[ImGuiCol_Button] = ImVec4(0.356f, 0.257f, 0.455f, 1.0f);
		style.Colors[ImGuiCol_ButtonHovered] = ImVec4(0.420f, 0.272f, 0.553f, 1.0f);
		style.Colors[ImGuiCol_ButtonActive] = ImVec4(0.647f, 0.349f, 0.902f, 1.0f);
		style.Colors[ImGuiCol_Header] = ImVec4(0.647f, 0.349f, 0.902f, 0.25f);
		style.Colors[ImGuiCol_HeaderHovered] = ImVec4(0.647f, 0.349f, 0.902f, 0.45f);
		style.Colors[ImGuiCol_HeaderActive] = ImVec4(0.647f, 0.349f, 0.902f, 0.8f);
		style.Colors[ImGuiCol_Separator] = ImVec4(0.65f, 0.65f, 0.68f, 0.62f);
		style.Colors[ImGuiCol_SeparatorHovered] = ImVec4(0.549f, 0.302f, 0.749f, 0.78f);
		style.Colors[ImGuiCol_SeparatorActive] = ImVec4(0.549f, 0.302f, 0.749f, 1.0f);
		style.Colors[ImGuiCol_ResizeGrip] = ImVec4(0.7f, 0.7f, 0.73f, 0.4f);
		style.Colors[ImGuiCol_ResizeGripHovered] = ImVec4(0.647f, 0.349f, 0.902f, 0.8f);
		style.Colors[ImGuiCol_ResizeGripActive] = ImVec4(0.647f, 0.349f, 0.902f, 0.95f);
	}
	if (mode == ThemeMode::Dark) {
		style.Colors[ImGuiCol_Tab] = ImVec4(0.549f, 0.302f, 0.749f, 0.931f);
		style.Colors[ImGuiCol_TabHovered] = ImVec4(0.647f, 0.349f, 0.902f, 0.8f);
		style.Colors[ImGuiCol_TabActive] = ImVec4(0.20784314f, 0.20784314f, 0.20784314f, 1.0f);
		style.Colors[ImGuiCol_TabUnfocused] = ImVec4(0.91764706f, 0.9254902f, 0.93333334f, 0.9862f);
		style.Colors[ImGuiCol_TabUnfocusedActive] = ImVec4(0.780f, 0.702f, 0.878f, 1.0f);
		style.Colors[ImGuiCol_PlotLines] = ImVec4(0.3882353f, 0.3882353f, 0.3882353f, 1.0f);
		style.Colors[ImGuiCol_PlotLinesHovered] = ImVec4(1.0f, 0.42745098f, 0.34901962f, 1.0f);
		style.Colors[ImGuiCol_PlotHistogram] = ImVec4(0.8980392f, 0.69803923f, 0.0f, 1.0f);
		style.Colors[ImGuiCol_PlotHistogramHovered] = ImVec4(1.0f, 0.44705883f, 0.0f, 1.0f);
		style.Colors[ImGuiCol_TableHeaderBg] = ImVec4(0.20f, 0.185f, 0.27f, 1.0f);
		style.Colors[ImGuiCol_TableBorderStrong] = ImVec4(0.5686275f, 0.5686275f, 0.6392157f, 1.0f);
		style.Colors[ImGuiCol_TableBorderLight] = ImVec4(0.6784314f, 0.6784314f, 0.7372549f, 1.0f);
		style.Colors[ImGuiCol_TableRowBg] = ImVec4(0.0f, 0.0f, 0.0f, 0.0f);
		style.Colors[ImGuiCol_TableRowBgAlt] = ImVec4(0.29803923f, 0.29803923f, 0.29803923f, 0.09f);
		style.Colors[ImGuiCol_TextSelectedBg] = ImVec4(0.647f, 0.349f, 0.902f, 0.35f);
		style.Colors[ImGuiCol_DragDropTarget] = ImVec4(0.647f, 0.349f, 0.902f, 0.95f);
		style.Colors[ImGuiCol_NavHighlight] = ImVec4(0.647f, 0.349f, 0.902f, 0.8f);
		style.Colors[ImGuiCol_NavWindowingHighlight] = ImVec4(0.69803923f, 0.69803923f, 0.69803923f, 0.7f);
		style.Colors[ImGuiCol_NavWindowingDimBg] = ImVec4(0.2f, 0.2f, 0.2f, 0.2f);
		style.Colors[ImGuiCol_ModalWindowDimBg] = ImVec4(0.2f, 0.2f, 0.2f, 0.35f);
	} else {
		style.Colors[ImGuiCol_Tab] = ImVec4(0.647f, 0.349f, 0.902f, 0.7f);
		style.Colors[ImGuiCol_TabHovered] = ImVec4(0.700f, 0.450f, 0.951f, 0.8f);
		style.Colors[ImGuiCol_TabActive] = ImVec4(0.95f, 0.95f, 0.96f, 1.0f);
		style.Colors[ImGuiCol_TabUnfocused] = ImVec4(0.85f, 0.85f, 0.87f, 0.9f);
		style.Colors[ImGuiCol_TabUnfocusedActive] = ImVec4(0.88f, 0.85f, 0.92f, 1.0f);
		style.Colors[ImGuiCol_PlotLines] = ImVec4(0.5f, 0.5f, 0.5f, 1.0f);
		style.Colors[ImGuiCol_PlotLinesHovered] = ImVec4(1.0f, 0.42745098f, 0.34901962f, 1.0f);
		style.Colors[ImGuiCol_PlotHistogram] = ImVec4(0.8980392f, 0.69803923f, 0.0f, 1.0f);
		style.Colors[ImGuiCol_PlotHistogramHovered] = ImVec4(1.0f, 0.44705883f, 0.0f, 1.0f);
		style.Colors[ImGuiCol_TableHeaderBg] = ImVec4(0.88f, 0.875f, 0.90f, 1.0f);
		style.Colors[ImGuiCol_TableBorderStrong] = ImVec4(0.6f, 0.6f, 0.65f, 1.0f);
		style.Colors[ImGuiCol_TableBorderLight] = ImVec4(0.75f, 0.75f, 0.78f, 1.0f);
		style.Colors[ImGuiCol_TableRowBg] = ImVec4(0.0f, 0.0f, 0.0f, 0.0f);
		style.Colors[ImGuiCol_TableRowBgAlt] = ImVec4(0.3f, 0.3f, 0.35f, 0.06f);
		style.Colors[ImGuiCol_TextSelectedBg] = ImVec4(0.647f, 0.349f, 0.902f, 0.35f);
		style.Colors[ImGuiCol_DragDropTarget] = ImVec4(0.647f, 0.349f, 0.902f, 0.95f);
		style.Colors[ImGuiCol_NavHighlight] = ImVec4(0.647f, 0.349f, 0.902f, 0.8f);
		style.Colors[ImGuiCol_NavWindowingHighlight] = ImVec4(0.4f, 0.4f, 0.4f, 0.7f);
		style.Colors[ImGuiCol_NavWindowingDimBg] = ImVec4(0.8f, 0.8f, 0.8f, 0.2f);
		style.Colors[ImGuiCol_ModalWindowDimBg] = ImVec4(0.8f, 0.8f, 0.8f, 0.35f);
	}

	MetalTheme& metal = metalTheme();
	metal.default_text = style.Colors[ImGuiCol_Text];
	if (mode == ThemeMode::Dark) {
		metal.highlight = ImVec4(1.0f, 1.0f, 1.0f, 0.45f);
		metal.inner_shadow = ImVec4(0.0f, 0.0f, 0.0f, 0.25f);
		metal.drop_shadow = ImVec4(0.0f, 0.0f, 0.0f, 0.6f);
		metal.border_shade = -0.3f;
	} else {
		metal.highlight = ImVec4(1.0f, 1.0f, 1.0f, 0.55f);
		metal.inner_shadow = ImVec4(0.0f, 0.0f, 0.0f, 0.2f);
		metal.drop_shadow = ImVec4(0.24f, 0.16f, 0.35f, 0.18f);
		metal.border_shade = -0.1f;
	}
}

}