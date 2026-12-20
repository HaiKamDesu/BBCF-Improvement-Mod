#include <winsock2.h>
#include <Windows.h>
#include <iphlpapi.h>

#include "NetLinkType.h"

#include <cstdlib>
#include <cwchar>
#include <cwctype>
#include <string>

namespace
{
	// VPN and tunnel adapters (WireGuard, OpenVPN TAP, Wintun-based clients such as Clash/Mihomo,
	// Amnezia, Tailscale...). Their routes win GetBestInterface even when the game itself is
	// split-tunnelled out, and some report a Wi-Fi or Ethernet IfType, so the description is
	// checked too. The text is only compared here, never kept.
	bool LooksLikeVpn(const IP_ADAPTER_ADDRESSES* a)
	{
		// 53 IF_TYPE_PROP_VIRTUAL, 131 IF_TYPE_TUNNEL, 23 IF_TYPE_PPP.
		if (a->IfType == 53 || a->IfType == 131 || a->IfType == 23)
			return true;
		if (!a->Description)
			return false;
		wchar_t lower[256] = {};
		for (int i = 0; i < 255 && a->Description[i]; ++i)
			lower[i] = (wchar_t)towlower(a->Description[i]);
		static const wchar_t* const kWords[] = {
			L"vpn", L"tunnel", L"wintun", L"wireguard", L"wiresock", L"openvpn", L"tap-windows",
			L"nordlynx", L"tailscale", L"zerotier", L"hamachi", L"mihomo", L"clash", L"amnezia",
			L"mullvad", L"proton", L"softether", L"fortinet", L"cisco anyconnect", L"radmin",
		};
		for (const wchar_t* word : kWords)
			if (wcsstr(lower, word))
				return true;
		return false;
	}

	// Under Wine/Proton an adapter's Description is the Linux interface name (wlp3s0, enp4s0),
	// and Wine reports IfType 71 only when the old wireless-extensions ioctl answers - kernels
	// without CONFIG_CFG80211_WEXT and Wi-Fi 7/MLO cards report a Wi-Fi card as Ethernet (6).
	// The interface's sysfs node says it directly: /sys/class/net/<name>/wireless or phy80211
	// exists only for Wi-Fi. Wine maps \\?\unix\ to the Linux root.
	bool IsWine()
	{
		const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
		return ntdll && GetProcAddress(ntdll, "wine_get_version");
	}

	bool LinuxInterfaceIsWireless(const IP_ADAPTER_ADDRESSES* a)
	{
		if (!a->Description || !a->Description[0] || wcslen(a->Description) > 32)
			return false;
		for (const wchar_t* sub : { L"wireless", L"phy80211" })
		{
			const std::wstring path = std::wstring(L"\\\\?\\unix\\sys\\class\\net\\") + a->Description + L"\\" + sub;
			if (GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES)
				return true;
		}
		return wcsncmp(a->Description, L"wl", 2) == 0;   // systemd predictable names: wlp*, wlan*
	}
}

#pragma comment(lib, "iphlpapi.lib")
#pragma comment(lib, "ws2_32.lib")

int NetLinkType::Detect(unsigned long remoteIpHostOrder)
{
	DWORD ifIndex = 0;
	const IPAddr dest = htonl(remoteIpHostOrder ? remoteIpHostOrder : 0x01010101ul);
	if (GetBestInterface(dest, &ifIndex) != NO_ERROR)
		return 0;

	int result = 0;
	ULONG size = 16 * 1024;
	for (int attempt = 0; attempt < 3; ++attempt)
	{
		IP_ADAPTER_ADDRESSES* list = (IP_ADAPTER_ADDRESSES*)malloc(size);
		if (!list)
			break;
		const ULONG flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER | GAA_FLAG_SKIP_FRIENDLY_NAME;
		const ULONG rc = GetAdaptersAddresses(AF_INET, flags, nullptr, list, &size);
		if (rc == ERROR_BUFFER_OVERFLOW)
		{
			free(list);
			continue;
		}
		if (rc == NO_ERROR)
		{
			for (IP_ADAPTER_ADDRESSES* a = list; a; a = a->Next)
			{
				if (a->IfIndex != ifIndex)
					continue;
				// VPN/tunnel first (3); then 71 = IF_TYPE_IEEE80211 (Wi-Fi), 6 =
				// IF_TYPE_ETHERNET_CSMACD (wired). Anything else (mobile broadband, odd USB
				// tethering) = unknown.
				if (LooksLikeVpn(a))
					result = 3;
				else if (a->IfType == 71 || (a->IfType == 6 && IsWine() && LinuxInterfaceIsWireless(a)))
					result = 2;
				else if (a->IfType == 6)
					result = 1;
				break;
			}
		}
		free(list);
		break;
	}
	return result;
}
