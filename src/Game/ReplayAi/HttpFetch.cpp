// A plain HTTP(S) GET through WinHTTP, for the replay file downloads (ReplayDb::Download).
// WinINet, which the mod's other downloads use, allows only a handful of connections to one
// server per process whatever is asked of it: sixteen download threads ran as six (125 files
// in 260 s, 2026-11-15). WinHTTP has no such limit. Kept in a file of its own because
// winhttp.h and wininet.h cannot be included together.
#include <Windows.h>
#include <winhttp.h>
#include <string>

#pragma comment(lib, "winhttp.lib")

namespace ReplayDb
{
// The answer's status (0 when there was none) and its body, whatever the status. post: sent as
// the body of a POST (text/plain) instead of a GET.
int HttpRequest(const std::wstring& host, int port, bool tls, const std::wstring& path, const std::string* post, std::string& body)
{
	body.clear();
	DWORD status = 0;
	HINTERNET session = WinHttpOpen(L"BBCF-IM", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
	HINTERNET connection = nullptr, request = nullptr;
	if (session)
	{
		WinHttpSetTimeouts(session, 10000, 10000, 30000, 120000);
		connection = WinHttpConnect(session, host.c_str(), (INTERNET_PORT)port, 0);
	}
	if (connection)
		request = WinHttpOpenRequest(connection, post ? L"POST" : L"GET", path.c_str(), nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, tls ? WINHTTP_FLAG_SECURE : 0);
	if (request)
	{
		// Ask for gzip and let WinHTTP undo it (Windows 8.1 and later; elsewhere the option is
		// refused and the server sends the plain file as before). The replay server sends its
		// stored .gz as it is then: nothing to decompress there, a fifth of the bytes.
		DWORD decompress = WINHTTP_DECOMPRESSION_FLAG_GZIP | WINHTTP_DECOMPRESSION_FLAG_DEFLATE;
		WinHttpSetOption(request, WINHTTP_OPTION_DECOMPRESSION, &decompress, sizeof(decompress));
	}
	const wchar_t* postHeaders = L"Content-Type: text/plain\r\n";
	if (request && (post ? WinHttpSendRequest(request, postHeaders, (DWORD)-1L, (LPVOID)post->data(), (DWORD)post->size(), (DWORD)post->size(), 0)
		: WinHttpSendRequest(request, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0)) &&
		WinHttpReceiveResponse(request, nullptr))
	{
		DWORD size = sizeof(status);
		WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &status, &size, WINHTTP_NO_HEADER_INDEX);
		for (;;)
		{
			DWORD available = 0;
			if (!WinHttpQueryDataAvailable(request, &available))
			{
				status = 0;
				break;
			}
			if (available == 0)
				break;
			const size_t at = body.size();
			body.resize(at + available);
			DWORD read = 0;
			if (!WinHttpReadData(request, &body[at], available, &read))
			{
				status = 0;
				break;
			}
			body.resize(at + read);
			if (read == 0 || body.size() > (16u << 20))
				break;
		}
	}
	if (request) WinHttpCloseHandle(request);
	if (connection) WinHttpCloseHandle(connection);
	if (session) WinHttpCloseHandle(session);
	return (int)status;
}

int HttpGet(const std::wstring& host, int port, bool tls, const std::wstring& path, std::string& body)
{
	return HttpRequest(host, port, tls, path, nullptr, body);
}

// For the connection test (ConnectionTest.cpp): one GET as HttpRequest makes it, with the
// given timeout. Returns the status (0 when there was no answer; then error is WinHTTP's error
// number) and at most maxBody bytes of the body: a download is not read to its end.
int HttpProbe(const std::wstring& host, int port, bool tls, const std::wstring& path, int timeoutMs, size_t maxBody,
	std::string& body, unsigned long& error)
{
	body.clear();
	error = 0;
	DWORD status = 0;
	HINTERNET session = WinHttpOpen(L"BBCF-IM", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
	HINTERNET connection = nullptr, request = nullptr;
	if (session)
	{
		WinHttpSetTimeouts(session, timeoutMs, timeoutMs, timeoutMs, timeoutMs);
		connection = WinHttpConnect(session, host.c_str(), (INTERNET_PORT)port, 0);
	}
	if (connection)
		request = WinHttpOpenRequest(connection, L"GET", path.c_str(), nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, tls ? WINHTTP_FLAG_SECURE : 0);
	if (!request)
		error = GetLastError();
	else if (WinHttpSendRequest(request, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
		WinHttpReceiveResponse(request, nullptr))
	{
		DWORD size = sizeof(status);
		WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &status, &size, WINHTTP_NO_HEADER_INDEX);
		while (body.size() < maxBody)
		{
			DWORD available = 0;
			if (!WinHttpQueryDataAvailable(request, &available) || available == 0)
				break;
			const size_t at = body.size();
			body.resize(at + available);
			DWORD read = 0;
			if (!WinHttpReadData(request, &body[at], available, &read))
			{
				body.resize(at);
				break;
			}
			body.resize(at + read);
			if (read == 0)
				break;
		}
	}
	else
		error = GetLastError();
	if (request) WinHttpCloseHandle(request);
	if (connection) WinHttpCloseHandle(connection);
	if (session) WinHttpCloseHandle(session);
	return (int)status;
}

// The answer's body in a new char[] (the caller deletes it), its size returned; 0 and *out =
// nullptr on any failure or a status other than 200.
unsigned long HttpFetch(const std::wstring& host, int port, bool tls, const std::wstring& path, void** out)
{
	*out = nullptr;
	std::string body;
	if (HttpGet(host, port, tls, path, body) != 200 || body.empty())
		return 0;
	char* data = new char[body.size()];
	memcpy(data, body.data(), body.size());
	*out = data;
	return (unsigned long)body.size();
}
}
