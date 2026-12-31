#include "OffscreenImage.h"

#include "Core/logger.h"
#include "Core/utils.h"

#include "imgui.h"
#include "imgui_internal.h"
#include "imgui_impl_dx9.h"
#include "miniz.h"

#include <d3d9.h>
#include <atomic>
#include <cstdio>
#include <mutex>
#include <thread>
#include <vector>

namespace OffscreenImage
{
namespace
{
	enum State { State_Idle, State_Building, State_Built, State_Saving };

	IDirect3DDevice9* g_device = nullptr;
	ImFont* g_font = nullptr;

	std::mutex g_mutex;
	std::atomic<int> g_state{ State_Idle };
	int g_width = 0, g_height = 0;
	std::string g_path;
	DrawFn g_draw;
	DoneFn g_done;
	int g_maxWait = 0;
	int g_frames = 0;       // frames built so far
	int g_readyInRow = 0;   // frames in a row the picture said it was ready
	ImDrawList* g_list = nullptr;

	void Finish(const DoneFn& done, bool ok, const std::string& error)
	{
		if (ok)
		{
			LOG(1, "[OffscreenImage] saved %s\n", g_path.c_str());
		}
		else
		{
			LOG(1, "[OffscreenImage] FAILED %s: %s\n", g_path.c_str(), error.c_str());
		}
		if (done)
			done(ok, error);
	}

	// 0xAARRGGBB pixels (what an A8R8G8B8 surface holds, little-endian) into a PNG file.
	bool WritePng(const std::string& path, const std::vector<unsigned int>& pixels, int w, int h, std::string& error)
	{
		std::vector<unsigned char> rgba((size_t)w * h * 4);
		for (size_t i = 0; i < pixels.size(); ++i)
		{
			const unsigned int p = pixels[i];
			rgba[i * 4 + 0] = (p >> 16) & 0xFF;
			rgba[i * 4 + 1] = (p >> 8) & 0xFF;
			rgba[i * 4 + 2] = p & 0xFF;
			rgba[i * 4 + 3] = 0xFF;   // the card is opaque (blending leaves the target's alpha arbitrary)
		}
		size_t len = 0;
		void* png = tdefl_write_image_to_png_file_in_memory_ex(rgba.data(), w, h, 4, &len, MZ_DEFAULT_LEVEL, MZ_FALSE);
		if (!png)
		{
			error = "PNG encoding failed";
			return false;
		}
		FILE* f = nullptr;
		_wfopen_s(&f, utf8_to_utf16(path).c_str(), L"wb");
		bool ok = false;
		if (f)
		{
			ok = fwrite(png, 1, len, f) == len;
			ok = fclose(f) == 0 && ok;
			if (!ok)
				DeleteFileW(utf8_to_utf16(path).c_str());
		}
		mz_free(png);
		if (!ok)
			error = "could not write the file (" + std::to_string(GetLastError()) + ")";
		return ok;
	}

	// The built list into a render target of the picture's size, read back as pixels. The
	// game's render target, depth buffer and device state are put back as they were.
	bool Render(ImDrawList* list, int w, int h, std::vector<unsigned int>& out, std::string& error)
	{
		IDirect3DDevice9* d = g_device;
		if (!d)
		{
			error = "no graphics device";
			return false;
		}
		IDirect3DSurface9* oldRt = nullptr, * oldDs = nullptr, * rt = nullptr, * sys = nullptr;
		IDirect3DStateBlock9* state = nullptr;
		bool ok = SUCCEEDED(d->GetRenderTarget(0, &oldRt)) && oldRt;
		if (!ok)
			error = "no render target";
		d->GetDepthStencilSurface(&oldDs);   // (none is fine)
		if (ok && (FAILED(d->CreateStateBlock(D3DSBT_ALL, &state)) || !state))
		{
			ok = false;
			error = "CreateStateBlock failed";
		}
		if (ok)
		{
			const HRESULT hr = d->CreateRenderTarget(w, h, D3DFMT_A8R8G8B8, D3DMULTISAMPLE_NONE, 0, FALSE, &rt, nullptr);
			if (FAILED(hr) || !rt)
			{
				ok = false;
				error = "CreateRenderTarget failed (0x" + std::to_string((unsigned long)hr) + ")";
			}
		}
		if (ok)
		{
			d->SetRenderTarget(0, rt);
			d->SetDepthStencilSurface(nullptr);   // the game's may be smaller than the picture
			D3DVIEWPORT9 vp = { 0, 0, (DWORD)w, (DWORD)h, 0.0f, 1.0f };
			d->SetViewport(&vp);
			d->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
			d->Clear(0, nullptr, D3DCLEAR_TARGET, D3DCOLOR_ARGB(255, 0, 0, 0), 1.0f, 0);

			ImDrawData data;
			data.Valid = true;
			data.DisplayPos = ImVec2(0, 0);
			data.DisplaySize = ImVec2((float)w, (float)h);
			data.FramebufferScale = ImVec2(1, 1);
			data.Textures = nullptr;   // the overlay's render this frame already uploaded the atlas
			data.AddDrawList(list);
			data.CmdListsCount = data.CmdLists.Size;
			ImGui_ImplDX9_RenderDrawData(&data);

			const HRESULT hr = d->CreateOffscreenPlainSurface(w, h, D3DFMT_A8R8G8B8, D3DPOOL_SYSTEMMEM, &sys, nullptr);
			ok = SUCCEEDED(hr) && sys && SUCCEEDED(d->GetRenderTargetData(rt, sys));
			if (!ok)
				error = "reading the picture back failed";
			D3DLOCKED_RECT lr = {};
			if (ok && SUCCEEDED(sys->LockRect(&lr, nullptr, D3DLOCK_READONLY)))
			{
				out.resize((size_t)w * h);
				for (int y = 0; y < h; ++y)
					memcpy(&out[(size_t)y * w], (const unsigned char*)lr.pBits + (size_t)y * lr.Pitch, (size_t)w * 4);
				sys->UnlockRect();
			}
			else if (ok)
			{
				ok = false;
				error = "LockRect failed";
			}
		}
		d->SetRenderTarget(0, oldRt);
		d->SetDepthStencilSurface(oldDs);
		if (state)
		{
			state->Apply();
			state->Release();
		}
		if (sys) sys->Release();
		if (rt) rt->Release();
		if (oldDs) oldDs->Release();
		if (oldRt) oldRt->Release();
		return ok;
	}
}

void Initialize(IDirect3DDevice9* device)
{
	g_device = device;
}

void SetFont(ImFont* font)
{
	g_font = font;
}

ImFont* Font()
{
	return g_font ? g_font : ImGui::GetFont();
}

bool Request(int width, int height, const std::string& pngPath, DrawFn draw, DoneFn done, int maxWaitFrames)
{
	std::lock_guard<std::mutex> lock(g_mutex);
	if (g_state != State_Idle || width <= 0 || height <= 0 || !draw)
		return false;
	g_width = width;
	g_height = height;
	g_path = pngPath;
	g_draw = std::move(draw);
	g_done = std::move(done);
	g_maxWait = maxWaitFrames;
	g_frames = 0;
	g_readyInRow = 0;
	g_state = State_Building;
	LOG(1, "[OffscreenImage] %dx%d -> %s\n", width, height, pngPath.c_str());
	return true;
}

bool Busy()
{
	return g_state != State_Idle;
}

void BuildPending()
{
	if (g_state != State_Building)
		return;
	if (!g_list)
		g_list = IM_NEW(ImDrawList)(ImGui::GetDrawListSharedData());
	ImDrawList* list = g_list;
	list->_ResetForNewFrame();
	list->PushTexture(ImGui::GetIO().Fonts->TexRef);
	list->PushClipRect(ImVec2(0, 0), ImVec2((float)g_width, (float)g_height), false);
	bool ready = false;
	try
	{
		ready = g_draw(list, ImVec2((float)g_width, (float)g_height));
	}
	catch (...)
	{
		ready = false;
	}
	list->PopClipRect();
	list->PopTexture();
	++g_frames;
	g_readyInRow = ready ? g_readyInRow + 1 : 0;
	// Two ready frames in a row: the first one's new glyphs are in the font texture by now.
	if (g_readyInRow >= 2)
	{
		g_state = State_Built;
		return;
	}
	// Past the wait with something still loading: no picture. One drawn now would be saved
	// without it (a stretched thumbnail, the wrong colours), and nobody would know.
	if (g_frames > g_maxWait)
	{
		LOG(1, "[OffscreenImage] gave up after %d frames: what the picture shows had not loaded\n", g_frames);
		IM_DELETE(g_list);
		g_list = nullptr;
		g_draw = nullptr;
		DoneFn done = std::move(g_done);
		g_done = nullptr;
		Finish(done, false, "what it shows was still loading after " + std::to_string(g_frames) + " frames; try again");
		g_state = State_Idle;
	}
}

void RenderPending()
{
	if (g_state != State_Built)
		return;
	std::vector<unsigned int> pixels;
	std::string error;
	const int w = g_width, h = g_height;
	const bool ok = Render(g_list, w, h, pixels, error);
	// Not kept: ~a MB of vertices, and a draw list still registered with ImGui's shared data at
	// exit trips its destructor's assert (a Debug build then hangs on the hidden assert box).
	IM_DELETE(g_list);
	g_list = nullptr;
	g_draw = nullptr;
	DoneFn done = std::move(g_done);
	g_done = nullptr;
	if (!ok)
	{
		Finish(done, false, error);
		g_state = State_Idle;
		return;
	}
	g_state = State_Saving;
	const std::string path = g_path;
	try
	{
		std::thread([pixels = std::move(pixels), w, h, path, done]() {
			std::string err;
			const bool saved = WritePng(path, pixels, w, h, err);
			Finish(done, saved, err);
			g_state = State_Idle;
		}).detach();
	}
	catch (...)
	{
		Finish(done, false, "could not start the save");
		g_state = State_Idle;
	}
}
}
