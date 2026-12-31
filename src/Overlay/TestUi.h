#pragma once

// Developer builds (BBCF_DEV_TOOLS) under TestLink: drives and photographs the overlay without
// the window having focus or anything taking the keyboard, so a UI test never needs the PC.
// TestLink commands (BBCF_IM\testlink_cmd.txt):
//   ui.menu <page 0-6>      the F1 menu open on that page (0 Game ... 5 Look & Sound, 6 Controllers)
//   ui.jukebox              the Jukebox open
//   ui.close                both closed
//   ui.move <x> <y>         the overlay's mouse there (game window pixels)
//   ui.click <x> <y> [r]    a click there (r: the right button)
//   ui.shot <path>          the next frame, overlay included, saved as a 32-bit BMP
//   ui.drag x1 y1 x2 y2 [r|alt]  press, glide, release (alt: Alt held)
//   ui.key [ctrl+][shift+]<a-z|enter|space|left|right|up|down|[|]|delete|escape>
//   ui.hotkey <binding>     a mod hotkey pressed ("Ctrl+F12"), focus or not; also answers a rebind prompt
//   ui.wheel x y n [ctrl]   n notches there (ctrl: Ctrl held)
//   ui.colours <char> [slot]  every colour slot of a character (Palette/ColourSlotArt.h); -1 closes
// The overlay's mouse comes from these, not from Windows, until ui.release.
struct IDirect3DDevice9;
namespace TestUi
{
	void BeforeNewFrame();                      // just before ImGui::NewFrame
	void AfterOverlay(IDirect3DDevice9* device);   // after the overlay is drawn into the frame
	void Shot(const char* path);                   // as "ui.shot <path>", from code (a timed shot)
}
