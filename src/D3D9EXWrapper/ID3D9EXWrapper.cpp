#include "Game/ReplayAi/BotFarm.h"
#include "ID3D9EXWrapper.h"

#include "ID3D9EXWrapper_Device.h"

#include "Core/interfaces.h"
#include "Core/logger.h"

Direct3D9ExWrapper::Direct3D9ExWrapper(IDirect3D9Ex **ppIDirect3D9Ex)
{
	LOG(1, "cDirect3D9ExWrapper\n");

	Direct3D9Ex = *ppIDirect3D9Ex;
	*ppIDirect3D9Ex = this;
}

Direct3D9ExWrapper::~Direct3D9ExWrapper() {}

HRESULT APIENTRY Direct3D9ExWrapper::RegisterSoftwareDevice(void* pInitializeFunction)
{
	return Direct3D9Ex->RegisterSoftwareDevice(pInitializeFunction);
}

HRESULT APIENTRY Direct3D9ExWrapper::QueryInterface(const IID &riid, void **ppvObj)
{
	HRESULT hRes = Direct3D9Ex->QueryInterface(riid, ppvObj);

	if (hRes == S_OK)
		*ppvObj = this;
	else
		*ppvObj = NULL;

	return hRes;
}

ULONG APIENTRY Direct3D9ExWrapper::AddRef()
{
	return Direct3D9Ex->AddRef();
}

ULONG APIENTRY Direct3D9ExWrapper::Release()
{
	ULONG res = Direct3D9Ex->Release();

	if (res == 0)
		delete this;

	return res;
}

UINT APIENTRY Direct3D9ExWrapper::GetAdapterCount()
{
	return Direct3D9Ex->GetAdapterCount();
}

HRESULT APIENTRY Direct3D9ExWrapper::GetAdapterIdentifier(UINT Adapter, DWORD Flags, D3DADAPTER_IDENTIFIER9* pIdentifier)
{
	return Direct3D9Ex->GetAdapterIdentifier(Adapter, Flags, pIdentifier);
}

UINT APIENTRY Direct3D9ExWrapper::GetAdapterModeCount(UINT Adapter, D3DFORMAT Format)
{
	return Direct3D9Ex->GetAdapterModeCount(Adapter, Format);
}

HRESULT APIENTRY Direct3D9ExWrapper::EnumAdapterModes(UINT Adapter, D3DFORMAT Format, UINT Mode, D3DDISPLAYMODE* pMode)
{
	//LOG(1, "EnumAdapterModes\n");
	HRESULT ret = Direct3D9Ex->EnumAdapterModes(Adapter, Format, Mode, pMode);
	//LOG(1, "\t- Adapter: %u\n", Adapter);
	//LOG(1, "\t- Format: %d\n", Format);
	//LOG(1, "\t- Mode: %u\n", Mode);
	//LOG(1, "\t- ReturnFormat: %d\n", pMode->Format);
	//LOG(1, "\t- ReturnWidth: %u\n", pMode->Width);
	//LOG(1, "\t- ReturnHeight: %d\n", pMode->Height);
	//LOG(1, "\t- ReturnRefreshRate: %u\n", pMode->RefreshRate);
	//Settings::savedSettings.adapterRefreshRate = pMode->RefreshRate;
	return ret;
}

HRESULT APIENTRY Direct3D9ExWrapper::GetAdapterDisplayMode(UINT Adapter, D3DDISPLAYMODE* pMode)
{
	return Direct3D9Ex->GetAdapterDisplayMode(Adapter, pMode);
}

HRESULT APIENTRY Direct3D9ExWrapper::CheckDeviceType(UINT Adapter, D3DDEVTYPE DevType, D3DFORMAT AdapterFormat, D3DFORMAT BackBufferFormat, BOOL bWindowed)
{
	return Direct3D9Ex->CheckDeviceType(Adapter, DevType, AdapterFormat, BackBufferFormat, bWindowed);
}

HRESULT APIENTRY Direct3D9ExWrapper::CheckDeviceFormat(UINT Adapter, D3DDEVTYPE DeviceType, D3DFORMAT AdapterFormat, DWORD Usage, D3DRESOURCETYPE RType, D3DFORMAT CheckFormat)
{
	return Direct3D9Ex->CheckDeviceFormat(Adapter, DeviceType, AdapterFormat, Usage, RType, CheckFormat);
}

HRESULT APIENTRY Direct3D9ExWrapper::CheckDeviceMultiSampleType(UINT Adapter, D3DDEVTYPE DeviceType, D3DFORMAT SurfaceFormat, BOOL Windowed, D3DMULTISAMPLE_TYPE MultiSampleType, DWORD* pQualityLevels)
{
	return Direct3D9Ex->CheckDeviceMultiSampleType(Adapter, DeviceType, SurfaceFormat, Windowed, MultiSampleType, pQualityLevels);
}

HRESULT APIENTRY Direct3D9ExWrapper::CheckDepthStencilMatch(UINT Adapter, D3DDEVTYPE DeviceType, D3DFORMAT AdapterFormat, D3DFORMAT RenderTargetFormat, D3DFORMAT DepthStencilFormat)
{
	return Direct3D9Ex->CheckDepthStencilMatch(Adapter, DeviceType, AdapterFormat, RenderTargetFormat, DepthStencilFormat);
}

HRESULT APIENTRY Direct3D9ExWrapper::CheckDeviceFormatConversion(UINT Adapter, D3DDEVTYPE DeviceType, D3DFORMAT SourceFormat, D3DFORMAT TargetFormat)
{
	return Direct3D9Ex->CheckDeviceFormatConversion(Adapter, DeviceType, SourceFormat, TargetFormat);
}

HRESULT APIENTRY Direct3D9ExWrapper::GetDeviceCaps(UINT Adapter, D3DDEVTYPE DeviceType, D3DCAPS9* pCaps)
{
	return Direct3D9Ex->GetDeviceCaps(Adapter, DeviceType, pCaps);
}

HMONITOR APIENTRY Direct3D9ExWrapper::GetAdapterMonitor(UINT Adapter)
{
	return Direct3D9Ex->GetAdapterMonitor(Adapter);
}

// Only CreateDeviceEx below constructs the Direct3DDevice9ExWrapper, and that
// wrapper is what puts the overlay on screen. This method used to hand the
// device straight back unwrapped, so a caller that reached us through the
// legacy Direct3DCreate9 entry point - which calls CreateDevice, never
// CreateDeviceEx - got a wrapped factory producing an unwrapped device, and
// still no overlay.
//
// Routing through our own CreateDeviceEx keeps a single wrapping site and gives
// the legacy path the identical treatment the normal path gets: the same
// logging, the same Settings::applySettingsIni, the same device wrapper.
// D3D permits this - a device made from an IDirect3D9Ex is an Ex device either
// way - the only difference being that CreateDeviceEx wants the fullscreen mode
// spelled out rather than inferred.
//
// If Ex creation refuses these particular parameters, the original unwrapped
// call still runs, so this can lose the overlay but never the device.
namespace
{
	// D3D9 rules: hDeviceWindow is the render target and may be null, in which case
	// hFocusWindow is used. Either one is authoritative in a way that counting
	// CreateWindowExW calls never was.
	void AdoptGameWindowFromPresentParams(HWND hFocusWindow,
		const D3DPRESENT_PARAMETERS* pPresentationParameters, const char* source)
	{
		HWND target = pPresentationParameters != nullptr ? pPresentationParameters->hDeviceWindow : nullptr;
		if (target == nullptr)
		{
			target = hFocusWindow;
		}

		AdoptGameWindow(target, true, source);
	}
}

HRESULT APIENTRY Direct3D9ExWrapper::CreateDevice(UINT Adapter, D3DDEVTYPE DeviceType, HWND hFocusWindow, DWORD BehaviorFlags, D3DPRESENT_PARAMETERS *pPresentationParameters, IDirect3DDevice9 **ppReturnedDeviceInterface)
{
	Settings::WaitUntilLoaded(5000, "CreateDevice");
	LOG(1, "CreateDevice\n")

	if (pPresentationParameters != nullptr && ppReturnedDeviceInterface != nullptr)
	{
		// Required to be NULL when windowed and non-NULL when not; there is no
		// third option, which is why this is derived rather than passed along.
		D3DDISPLAYMODEEX fullscreenMode = {};
		D3DDISPLAYMODEEX* pFullscreenMode = nullptr;
		if (!pPresentationParameters->Windowed)
		{
			fullscreenMode.Size = sizeof(fullscreenMode);
			fullscreenMode.Width = pPresentationParameters->BackBufferWidth;
			fullscreenMode.Height = pPresentationParameters->BackBufferHeight;
			fullscreenMode.RefreshRate = pPresentationParameters->FullScreen_RefreshRateInHz;
			fullscreenMode.Format = pPresentationParameters->BackBufferFormat;
			fullscreenMode.ScanLineOrdering = D3DSCANLINEORDERING_PROGRESSIVE;
			pFullscreenMode = &fullscreenMode;
		}

		IDirect3DDevice9Ex* deviceEx = nullptr;
		const HRESULT hRetEx = CreateDeviceEx(Adapter, DeviceType, hFocusWindow, BehaviorFlags,
			pPresentationParameters, pFullscreenMode, &deviceEx);
		if (SUCCEEDED(hRetEx) && deviceEx != nullptr)
		{
			// deviceEx is the Direct3DDevice9ExWrapper by now; handing it back
			// as IDirect3DDevice9* is a plain upcast.
			*ppReturnedDeviceInterface = deviceEx;
			return hRetEx;
		}

		LOG(1, "CreateDevice: CreateDeviceEx refused these parameters (0x%08X); "
		       "falling back to an unwrapped legacy device - the overlay will NOT appear\n", hRetEx);
	}

	HRESULT hRet = Direct3D9Ex->CreateDevice(Adapter, DeviceType, hFocusWindow, BehaviorFlags, pPresentationParameters, ppReturnedDeviceInterface);

	if (SUCCEEDED(hRet))
	{
		// The unwrapped fallback path: no overlay, but the input hooks still need the right
		// window.
		AdoptGameWindowFromPresentParams(hFocusWindow, pPresentationParameters, "CreateDevice");
		Settings::applySettingsIni(pPresentationParameters);
	}

	return hRet;
}

UINT APIENTRY Direct3D9ExWrapper::GetAdapterModeCountEx(UINT Adapter, CONST D3DDISPLAYMODEFILTER* pFilter)
{
	return Direct3D9Ex->GetAdapterModeCountEx(Adapter, pFilter);
}

HRESULT APIENTRY Direct3D9ExWrapper::EnumAdapterModesEx(UINT Adapter, CONST D3DDISPLAYMODEFILTER* pFilter, UINT Mode, D3DDISPLAYMODEEX* pMode)
{
	return Direct3D9Ex->EnumAdapterModesEx(Adapter, pFilter, Mode, pMode);
}

HRESULT APIENTRY Direct3D9ExWrapper::GetAdapterDisplayModeEx(UINT Adapter, D3DDISPLAYMODEEX* pMode, D3DDISPLAYROTATION* pRotation)
{
	return Direct3D9Ex->GetAdapterDisplayModeEx(Adapter, pMode, pRotation);
}

HRESULT APIENTRY Direct3D9ExWrapper::CreateDeviceEx(UINT Adapter, D3DDEVTYPE DeviceType, HWND hFocusWindow, DWORD BehaviorFlags, D3DPRESENT_PARAMETERS* pPresentationParameters, D3DDISPLAYMODEEX* pFullscreenDisplayMode, IDirect3DDevice9Ex** ppReturnedDeviceInterface)
{
	Settings::WaitUntilLoaded(5000, "CreateDeviceEx");
	LOG(1, "CreateDeviceEx:\n");
	LOG(1, "\tAdapter: %d\n\tDeviceType: %d\n\thFocusWindow: 0x%p\n\tBehaviorFlags: 0x%p\n",
		Adapter, DeviceType, hFocusWindow, BehaviorFlags);

	logD3DPParams(pPresentationParameters, true);

	HRESULT hRet = E_FAIL;
	bool nullDevice = false;
	if (BotFarm::Headless() && pPresentationParameters)
	{
		// A hidden Replay AI worker never shows a frame: it gets Direct3D's null device, which
		// accepts every call and renders nothing. No display driver is involved at all - with
		// real devices, several copies starting together froze or crashed inside the driver
		// (nvgpucomp32 / nvd3dum, 2026-11-13) or failed to get a device.
		D3DPRESENT_PARAMETERS pp = *pPresentationParameters;
		pp.Windowed = TRUE;
		pp.FullScreen_RefreshRateInHz = 0;
		pp.MultiSampleType = D3DMULTISAMPLE_NONE;
		pp.MultiSampleQuality = 0;
		pp.PresentationInterval = D3DPRESENT_INTERVAL_IMMEDIATE;
		const DWORD flags = (BehaviorFlags & ~(D3DCREATE_HARDWARE_VERTEXPROCESSING | D3DCREATE_MIXED_VERTEXPROCESSING | D3DCREATE_PUREDEVICE))
			| D3DCREATE_SOFTWARE_VERTEXPROCESSING;
		hRet = Direct3D9Ex->CreateDeviceEx(Adapter, D3DDEVTYPE_NULLREF, hFocusWindow, flags, &pp, nullptr, ppReturnedDeviceInterface);
		nullDevice = SUCCEEDED(hRet);
		LOG(1, "[BotFarm] null graphics device: %s (0x%08X)\n", nullDevice ? "created" : "refused, using the real one", (unsigned)hRet);
		if (nullDevice)
			*pPresentationParameters = pp;
	}
	if (!nullDevice)
		hRet = Direct3D9Ex->CreateDeviceEx(Adapter, DeviceType, hFocusWindow, BehaviorFlags, pPresentationParameters, pFullscreenDisplayMode, ppReturnedDeviceInterface);

	if (SUCCEEDED(hRet))
	{
		LOG(1, "CreateDeviceEx created with original PresentationParameters\n");

		// Before the wrapper is built, so the overlay and the input hooks are pointed at the
		// right window from the first frame rather than at whatever CreateWindowExW counted.
		AdoptGameWindowFromPresentParams(hFocusWindow, pPresentationParameters, "CreateDeviceEx");

		Settings::applySettingsIni(pPresentationParameters);
		logD3DPParams(pPresentationParameters, false);
		Direct3DDevice9ExWrapper *ret = new Direct3DDevice9ExWrapper(ppReturnedDeviceInterface, pPresentationParameters, this);
		ret->m_nullDevice = nullDevice;
	}
	else
	{
		LOG(1, "CreateDeviceEx failed to be created with original PresentationParameters\n");
	}

	return hRet;
}

HRESULT APIENTRY Direct3D9ExWrapper::GetAdapterLUID(UINT Adapter, LUID * pLUID)
{
	return Direct3D9Ex->GetAdapterLUID(Adapter, pLUID);
}