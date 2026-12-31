#include "LogWindow.h"

#include "Core/NativeFileDialog.h"

#include "Core/Localization.h"
#include "Core/logger.h"
#include "Core/utils.h"
#include "Overlay/Widget/LabUi.h"

#include "imgui_internal.h"

#include <Windows.h>

#include <algorithm>
#include <cstring>
#include <mutex>
#include <thread>

namespace
{
	const char* kDebugFilePath = "BBCF_IM\\DEBUG.txt";
	const wchar_t* kDebugFilePathW = L"BBCF_IM\\DEBUG.txt";

	// Memory cap for the in-window mirror of DEBUG.txt. When the buffer
	// exceeds the cap it is trimmed back down to the retain size on a line
	// boundary; the full log always remains on disk.
	const size_t kMaxBufferBytes = 2 * 1024 * 1024;
	const size_t kRetainBufferBytes = 1536 * 1024;

	constexpr const char* kFileDialogOwner = "log_window";

	bool Contains(const char* begin, const char* end, const char* word)
	{
		const size_t n = strlen(word);
		for (const char* p = begin; p + n <= end; ++p)
			if (memcmp(p, word, n) == 0)
				return true;
		return false;
	}

	// One line of the log. Problems stand out (red for errors and crashes, gold for warnings),
	// and the "[date][thread][level]" stamp at the start is faint so the message reads first.
	// plain: one TextUnformatted, for copying to the clipboard as it is in the file.
	void DrawLine(const char* line, const char* end, bool plain)
	{
		if (plain)
		{
			ImGui::TextUnformatted(line, end);
			return;
		}
		ImU32 colour = LabUi::Soft();
		if (Contains(line, end, "error") || Contains(line, end, "Error") || Contains(line, end, "ERROR") ||
			Contains(line, end, "[Crash]") || Contains(line, end, "failed") || Contains(line, end, "FAILED"))
			colour = LabUi::Bad();
		else if (Contains(line, end, "warn") || Contains(line, end, "Warn") || Contains(line, end, "WARN"))
			colour = LabUi::Gold();

		// "[2026-12-16 11:35:04.376][T166692][L1] " - up to the "]" after the level.
		const char* stampEnd = nullptr;
		if (end - line > 4 && line[0] == '[')
		{
			for (const char* p = line; p + 3 < end && p - line < 64; ++p)
				if (p[0] == ']' && p[1] == '[' && p[2] == 'L')
				{
					const char* close = (const char*)memchr(p + 2, ']', end - (p + 2));
					if (close)
						stampEnd = close + 1;
					break;
				}
		}
		if (stampEnd)
		{
			ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(LabUi::Faint()));
			ImGui::TextUnformatted(line, stampEnd);
			ImGui::PopStyleColor();
			ImGui::SameLine(0.0f, 0.0f);
			line = stampEnd;
		}
		ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(colour));
		ImGui::TextUnformatted(line, end);
		ImGui::PopStyleColor();
	}
}

void LogWindow::BeforeDraw()
{
	ImGui::SetNextWindowSize(ImVec2(760, 460), ImGuiCond_FirstUseEver);
	// Solid, unlike the overlay's usual see-through windows: this one is read line by line.
	ImGui::SetNextWindowBgAlpha(0.97f);
}

void LogWindow::ResetView()
{
	m_fileBuffer.clear();
	m_lineOffsets.clear();
	m_trimmed = false;
}

void LogWindow::AppendChunk(const char* data, size_t len)
{
	m_fileBuffer.reserve(m_fileBuffer.size() + len);
	for (size_t i = 0; i < len; ++i)
	{
		if (data[i] == '\r')
			continue;
		if (data[i] == '\n')
			m_lineOffsets.push_back((int)m_fileBuffer.size());
		m_fileBuffer.push_back(data[i]);
	}
}

void LogWindow::TrimBufferIfNeeded()
{
	if (m_fileBuffer.size() <= kMaxBufferBytes)
		return;

	size_t cutPos = m_fileBuffer.size() - kRetainBufferBytes;
	const size_t nextNewline = m_fileBuffer.find('\n', cutPos);
	if (nextNewline != std::string::npos)
		cutPos = nextNewline + 1;

	m_fileBuffer.erase(0, cutPos);
	m_trimmed = true;

	m_lineOffsets.clear();
	for (size_t i = 0; i < m_fileBuffer.size(); ++i)
		if (m_fileBuffer[i] == '\n')
			m_lineOffsets.push_back((int)i);
}

void LogWindow::PollDebugFile()
{
	const double now = ImGui::GetTime();
	if (now < m_nextPollTime)
		return;
	m_nextPollTime = now + 0.25;

	HANDLE hFile = CreateFileW(kDebugFilePathW, GENERIC_READ,
		FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
		nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (hFile == INVALID_HANDLE_VALUE)
		return;

	LARGE_INTEGER fileSize = {};
	if (!GetFileSizeEx(hFile, &fileSize))
	{
		CloseHandle(hFile);
		return;
	}

	// File shrank: a new session truncated it, start over.
	if (fileSize.QuadPart < m_fileReadOffset)
	{
		ResetView();
		m_fileReadOffset = 0;
	}

	if (fileSize.QuadPart == m_fileReadOffset)
	{
		CloseHandle(hFile);
		return;
	}

	LARGE_INTEGER readPos;
	readPos.QuadPart = m_fileReadOffset;

	// Way behind (e.g. window opened late into a long session): jump to the tail.
	if (fileSize.QuadPart - m_fileReadOffset > (long long)kMaxBufferBytes)
	{
		readPos.QuadPart = fileSize.QuadPart - (long long)kRetainBufferBytes;
		ResetView();
		m_trimmed = true;
	}

	if (!SetFilePointerEx(hFile, readPos, nullptr, FILE_BEGIN))
	{
		CloseHandle(hFile);
		return;
	}

	const DWORD toRead = (DWORD)(fileSize.QuadPart - readPos.QuadPart);
	std::vector<char> chunk(toRead);
	DWORD bytesRead = 0;
	if (ReadFile(hFile, chunk.data(), toRead, &bytesRead, nullptr) && bytesRead > 0)
	{
		AppendChunk(chunk.data(), bytesRead);
		m_fileReadOffset = readPos.QuadPart + bytesRead;
	}

	CloseHandle(hFile);

	TrimBufferIfNeeded();
}

void LogWindow::DrawSaveAsButton()
{
	NativeFileDialog::Result result;
	if (NativeFileDialog::Consume(kFileDialogOwner, &result) && result.accepted)
	{
		// The copy happens here rather than on the dialog thread, so the only thing the
		// worker ever does is ask the user for a path.
		if (CopyFileA(kDebugFilePath, result.path.c_str(), FALSE) == TRUE)
			m_logger.Log("[system] Debug log saved to '%s'\n", result.path.c_str());
		else
			m_logger.Log("[error] Failed to save debug log to '%s'\n", result.path.c_str());
	}

	if (LabUi::IconTextButton("##log_save", LabUi::Icon_Download, Messages.Save_as(), false, NativeFileDialog::IsOpen()))
	{
		NativeFileDialog::Request request;
		request.save = true;
		request.title = L("Save debug log");
		request.filters.push_back({ L("Text file") + " (*.txt)", "*.txt" });
		request.defaultExtension = "txt";
		request.initialPath = "DEBUG.txt";
		NativeFileDialog::Open(kFileDialogOwner, request);
	}
	LabUi::ItemTip(L("Saves a copy of the whole DEBUG.txt, for a bug report.").c_str());
}

void LogWindow::Draw()
{
	PollDebugFile();
	LabUi::Scope look;
	const float em = LabUi::Em();

	// ---- the bar: search on the left, what to do with the log on the right
	const float side = ImGui::GetFrameHeight();
	const std::string copy = L("Copy");
	const float buttonPad = 10.0f * em + 16.0f * em + 6.0f * em + 10.0f * em;
	const float buttonsW = ImGui::CalcTextSize(copy.c_str()).x + ImGui::CalcTextSize(Messages.Save_as()).x + buttonPad * 2.0f + side + 6.0f * em * 3.0f;
	ImGui::SetNextItemWidth((std::max)(120.0f * em, ImGui::GetContentRegionAvail().x - buttonsW));
	if (ImGui::InputTextWithHint("##log_filter", L("Search the log...").c_str(), m_filter.InputBuf, IM_ARRAYSIZE(m_filter.InputBuf)))
		m_filter.Build();
	ImGui::SameLine(0.0f, 6.0f * em);
	const bool copyPressed = LabUi::IconTextButton("##log_copy", LabUi::Icon_Export, copy.c_str());
	LabUi::ItemTip(m_filter.IsActive() ? L("Copies the lines the search shows.").c_str() : L("Copies every line in this view.").c_str());
	ImGui::SameLine(0.0f, 6.0f * em);
	DrawSaveAsButton();
	ImGui::SameLine(0.0f, 6.0f * em);
	if (LabUi::IconButton("##log_clear", LabUi::Icon_Trash, side, LabUi::Soft(), L("Clear this view. DEBUG.txt itself keeps everything.").c_str()))
	{
		// Clears the view only; DEBUG.txt itself keeps everything.
		ResetView();
	}

	if (!IsLoggingEnabled())
	{
		LabUi::BeginBanner("##log_off", LabUi::Gold(0.14f));
		ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(LabUi::Gold()));
		ImGui::TextWrapped("%s", L("Debug logging is off. Turn on \"Generate debug logs\" in Settings to fill this window.").c_str());
		ImGui::PopStyleColor();
		LabUi::EndBanner();
	}

	// ---- the log, in a card
	const float footerH = ImGui::GetTextLineHeight() + ImGui::GetStyle().ItemSpacing.y;
	ImGui::PushStyleColor(ImGuiCol_ChildBg, ImGui::ColorConvertU32ToFloat4(LabUi::Row(LabUi::kCardAlpha)));
	ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(10.0f * em, 8.0f * em));
	ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 7.0f * em);
	ImGui::BeginChild("scrolling", ImVec2(0, -footerH), ImGuiChildFlags_AlwaysUseWindowPadding, ImGuiWindowFlags_HorizontalScrollbar);
	ImGui::PopStyleVar(2);
	ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0.0f, 2.0f * em));
	if (copyPressed)
	{
		ImGui::LogToClipboard();
		m_logger.Log(Messages.System_log_copied());
	}

	const char* bufBegin = m_fileBuffer.c_str();
	const char* bufEnd = bufBegin + m_fileBuffer.size();
	if (m_filter.IsActive() || copyPressed)
	{
		const char* line = bufBegin;
		for (int line_no = 0; line != NULL; line_no++)
		{
			const char* lineEnd = (line_no < (int)m_lineOffsets.size()) ? bufBegin + m_lineOffsets[line_no] : NULL;
			if (!m_filter.IsActive() || m_filter.PassFilter(line, lineEnd))
			{
				DrawLine(line, lineEnd ? lineEnd : bufEnd, copyPressed);
			}
			line = lineEnd && lineEnd + 1 < bufEnd ? lineEnd + 1 : NULL;
		}
	}
	else
	{
		// Clip to the visible lines so a large log stays cheap to draw.
		const int totalLines = (int)m_lineOffsets.size() + 1;
		ImGuiListClipper clipper;
		clipper.Begin(totalLines);
		while (clipper.Step())
		{
			for (int line_no = clipper.DisplayStart; line_no < clipper.DisplayEnd; line_no++)
			{
				const char* line = (line_no > 0) ? bufBegin + m_lineOffsets[line_no - 1] + 1 : bufBegin;
				const char* lineEnd = (line_no < (int)m_lineOffsets.size()) ? bufBegin + m_lineOffsets[line_no] : bufEnd;
				DrawLine(line, lineEnd, false);
			}
		}
		clipper.End();
	}
	ImGui::PopStyleVar();

	// Handle automatic scrolling
	if (m_prevScrollMaxY < ImGui::GetScrollMaxY())
	{
		// Scroll down automatically only if we didnt scroll up or we closed the window
		if (m_prevScrollMaxY - 5 <= ImGui::GetScrollY())
		{
			ImGui::SetScrollY(ImGui::GetScrollMaxY());
		}
		m_prevScrollMaxY = ImGui::GetScrollMaxY();
	}

	ImGui::EndChild();
	ImGui::PopStyleColor();

	// ---- under it: where this comes from, and whether older lines were dropped
	{
		const int lines = (int)m_lineOffsets.size();
		std::string status = FormatText(L("%d lines, live from BBCF_IM\\DEBUG.txt").c_str(), lines);
		if (m_trimmed)
			status += "  -  " + L("older lines were trimmed from this view; the full log is in the file");
		ImGui::TextDisabled("%s", status.c_str());
	}
}
