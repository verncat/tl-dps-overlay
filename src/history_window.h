#pragma once

#include <windows.h>

#include <filesystem>

namespace dps
{

// Messages sent to the overlay's main window, not the history popup.
inline constexpr UINT HISTORY_FINISH_REQUEST = WM_APP + 20;
inline constexpr UINT HISTORY_FINISH_COMPLETE = WM_APP + 21;

// Must be called on the overlay UI thread.
void historyBatchFinished(bool saved);

// Must be called on the overlay UI thread. Reuses the existing modeless window.
void openHistoryWindow(HWND owner);

struct HistoryGuildSnapshot;
// Writes one snapshot locally. The site variant is for import, not spreadsheets.
void writeGuildCsv(const std::filesystem::path &destination, const HistoryGuildSnapshot &snapshot, bool for_site);

}
