#pragma once
#include "IWindow.h"

#include "Game/CharData.h"

#include <imgui.h>
#include <d3dx9.h>

typedef unsigned int uint32_t;

class HitboxOverlay : public IWindow
{
public:
	bool drawHitboxHurtbox = true;
	bool drawOriginLine = false;
	bool drawBoundingBoxes = false;
	bool drawCollisionBoxes = false;
	bool drawRangeCheckBoxes = false;
	bool drawCharacterHitbox[2] = {true, true};

	HitboxOverlay(const std::string& windowTitle, bool windowClosable,
		ImGuiWindowFlags windowFlags)
		: IWindow(windowTitle, windowClosable, windowFlags) {}
	void Update() override;
	float& GetScale();
	// The box outline width and fill opacity, for the Overlays page's steppers.
	float& RectThickness() { return m_rectThickness; }
	float& RectFillTransparency() { return m_rectFillTransparency; }
	bool HasNullptrInData();

	// Reimplements the engine's own active-hitbox test (BBCF.exe+0x18C3E0). Public: the frame
	// history asks it too, so its Active frames are the ones that can really hit.
	static bool CanEntityHit(const CharData* entity);
	// The same test without the "hits already used" part: the attack is switched on, whether or
	// not it has connected yet. What frame data counts as active - a move's active frames are
	// the same whether its first frame hit or whiffed.
	static bool IsAttackSwitchedOn(const CharData* entity);
	// The second entity an attack's hitbox geometry can live on - Litchi's staff for her 5C.
	static CharData* GetLinkedBoxProvider(const CharData* entity);

protected:
	// Draws boxes and takes no mouse input at all.
	bool WantsMouseCursor() const override { return false; }
	
	void BeforeDraw() override;
	void Draw() override;
	void AfterDraw() override;

private:
	void fixAspectRatio(ImVec2& point);
	void DrawOriginLine(ImVec2 worldPos, float rotationRad);
	void DrawRangeCheckBoxes(ImVec2 worldPos, float rotationRad, const CharData* charObj);
	void DrawCollisionBoxes(ImVec2 worldPos, float rotationRad, const CharData* charObj);
	void DrawCollisionAreas(const CharData* charObj, const ImVec2 playerWorldPos,
		bool drawHitboxes, bool drawHurtboxes, bool drawEntityOverlays);

	bool IsOwnerEnabled(CharData* ownerCharInfo);
	bool WorldToScreen(LPDIRECT3DDEVICE9 pDevice, D3DXMATRIX* view, D3DXMATRIX* proj, D3DXVECTOR3* pos, D3DXVECTOR3* out);
	ImVec2 CalculateObjWorldPosition(const CharData* charObj);
	ImVec2 CalculateScreenPosition(ImVec2 worldPos);
	ImVec2 RotatePoint(ImVec2 center, float angleInRad, ImVec2 point);

	void RenderLine(const ImVec2& from, const ImVec2& to, uint32_t color, float thickness = 1.0f);
	void RenderCircle(const ImVec2& position, float radius, uint32_t color, float thickness = 1.0f, uint32_t segments = 16);
	void RenderCircleFilled(const ImVec2& position, float radius, uint32_t color, uint32_t segments = 16);
	void RenderRect(const ImVec2& pointA, const ImVec2& pointB, const ImVec2& pointC, const ImVec2& pointD, uint32_t color, float thickness = 1.0f);
	void RenderRect(const ImVec2& from, const ImVec2& to, uint32_t color, float rounding = 0.0f, uint32_t roundingCornersFlags = ImDrawFlags_RoundCornersAll, float thickness = 1.0f);
	void RenderRectFilled(const ImVec2& from, const ImVec2& to, uint32_t color, float rounding = 0.0f, uint32_t roundingCornersFlags = ImDrawFlags_RoundCornersAll);
	void RenderRectFilled(const ImVec2& pointA, const ImVec2& pointB, const ImVec2& pointC, const ImVec2& pointD, uint32_t color);

	// Literally a magic number as of now
	float m_scale = 0.346f;
	float m_rectThickness = 2.5f;
	float m_rectFillTransparency = 0.5f;

	// Aspect ratio fixes
	ImGuiIO io;
	float displayRatio;
	const char* aspectRatioAddress;

	ImGuiWindowFlags m_overlayWindowFlags = ImGuiWindowFlags_NoTitleBar
		| ImGuiWindowFlags_NoInputs
		| ImGuiWindowFlags_NoBringToFrontOnFocus
		| ImGuiWindowFlags_NoFocusOnAppearing;
};
