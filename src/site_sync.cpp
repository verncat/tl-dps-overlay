#include "site_sync.h"
#include "resource.h"

#include <wincred.h>
#include <winhttp.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <iterator>
#include <utility>
#include <atomic>
#include <memory>
#include <string>
#include <string_view>
#include <thread>

namespace dps
{
namespace
{
constexpr wchar_t credential_name[] = L"TL DPS Overlay / Site Sync";
constexpr UINT_PTR result_timer = 1;
constexpr std::size_t max_origin = 512;
constexpr std::size_t max_token = 512;

struct Secret
{
	std::array<wchar_t, max_token + 1> buffer{};
	Secret() = default;
	Secret(const Secret &) = delete;
	Secret &operator=(const Secret &) = delete;
	~Secret() { SecureZeroMemory(buffer.data(), sizeof(buffer)); }
};

struct WebHandle
{
	HINTERNET value;
	~WebHandle() { if (value) WinHttpCloseHandle(value); }
};

struct Stored
{
	PCREDENTIALW ptr = nullptr;
	Stored() { (void)CredReadW(credential_name, CRED_TYPE_GENERIC, 0, &ptr); }
	~Stored()
	{
		if (!ptr) return;
		if (ptr->CredentialBlob) SecureZeroMemory(ptr->CredentialBlob, ptr->CredentialBlobSize);
		CredFree(ptr);
	}
};

struct Site
{
	std::wstring origin;
	std::wstring host;
	INTERNET_PORT port = 0;
};

bool parse_site(std::wstring origin, Site &site)
{
	if (origin.size() < 9 || origin.size() > max_origin ||
		CompareStringOrdinal(origin.data(), 8, L"https://", 8, TRUE) != CSTR_EQUAL ||
		origin.find_first_of(L"@?#\\%\r\n\t ") != std::wstring::npos) return false;
	URL_COMPONENTS parts{};
	parts.dwStructSize = sizeof(parts);
	parts.dwSchemeLength = parts.dwHostNameLength = parts.dwUrlPathLength = parts.dwExtraInfoLength = 1;
	if (!WinHttpCrackUrl(origin.c_str(), static_cast<DWORD>(origin.size()), 0, &parts) || parts.nScheme != INTERNET_SCHEME_HTTPS ||
		!parts.dwHostNameLength || !parts.nPort || parts.dwExtraInfoLength ||
		(parts.dwUrlPathLength && std::wstring_view(parts.lpszUrlPath, parts.dwUrlPathLength) != L"/")) return false;
	std::wstring host(parts.lpszHostName, parts.dwHostNameLength);
	if (origin.back() == L'/') origin.pop_back();
	site = {std::move(origin), std::move(host), parts.nPort};
	return true;
}

bool valid_token(std::wstring_view token)
{
	if (token.empty() || token.size() > max_token) return false;
	bool padding = false;
	for (const wchar_t ch : token)
	{
		if (ch == L'=') { padding = true; continue; }
		if (padding || !((ch >= L'a' && ch <= L'z') || (ch >= L'A' && ch <= L'Z') || (ch >= L'0' && ch <= L'9') ||
			ch == L'-' || ch == L'_' || ch == L'.' || ch == L'~' || ch == L'+' || ch == L'/')) return false;
	}
	return token.front() != L'=';
}

enum class Result { pending, ok, denied, no_api, limited, failed };
struct Attempt
{
	Site site;
	Secret token;
	std::atomic<Result> result{Result::pending};
};

Result check_site(const Site &site, std::wstring_view token)
{
	const WebHandle session{WinHttpOpen(L"TL-DPS-Overlay/1", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
		WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0)};
	if (!session.value || !WinHttpSetTimeouts(session.value, 5000, 5000, 5000, 5000)) return Result::failed;
	DWORD protocols = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2 | WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_3;
	if (!WinHttpSetOption(session.value, WINHTTP_OPTION_SECURE_PROTOCOLS, &protocols, sizeof(protocols)))
	{
		protocols = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2;
		if (!WinHttpSetOption(session.value, WINHTTP_OPTION_SECURE_PROTOCOLS, &protocols, sizeof(protocols))) return Result::failed;
	}
	const WebHandle connection{WinHttpConnect(session.value, site.host.c_str(), site.port, 0)};
	if (!connection.value) return Result::failed;
	const WebHandle request{WinHttpOpenRequest(connection.value, L"GET", L"/api/v1/sync/context", nullptr,
		WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE)};
	DWORD disabled = WINHTTP_DISABLE_REDIRECTS | WINHTTP_DISABLE_COOKIES | WINHTTP_DISABLE_AUTHENTICATION;
	if (!request.value || !WinHttpSetOption(request.value, WINHTTP_OPTION_DISABLE_FEATURE, &disabled, sizeof(disabled))) return Result::failed;
	constexpr std::wstring_view prefix = L"Accept: application/json\r\nCache-Control: no-store\r\nAuthorization: Bearer ";
	std::array<wchar_t, prefix.size() + max_token + 1> header{};
	std::copy(prefix.begin(), prefix.end(), header.begin());
	std::copy(token.begin(), token.end(), header.begin() + prefix.size());
	const auto sent = WinHttpSendRequest(request.value, header.data(), static_cast<DWORD>(prefix.size() + token.size()),
		WINHTTP_NO_REQUEST_DATA, 0, 0, 0);
	SecureZeroMemory(header.data(), sizeof(header));
	if (!sent || !WinHttpReceiveResponse(request.value, nullptr)) return Result::failed;
	DWORD status = 0, size = sizeof(status);
	if (!WinHttpQueryHeaders(request.value, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX,
		&status, &size, WINHTTP_NO_HEADER_INDEX)) return Result::failed;
	if (status == 200)
	{
		wchar_t marker[16]{};
		DWORD marker_size = sizeof(marker);
		// A generic HTML/login page with status 200 is not authentication.
		if (!WinHttpQueryHeaders(request.value, WINHTTP_QUERY_CUSTOM, L"X-TL-Sync-Version", marker, &marker_size,
			WINHTTP_NO_HEADER_INDEX) || std::wstring_view(marker) != L"1") return Result::no_api;
		wchar_t content_type[128]{};
		DWORD content_size = sizeof(content_type);
		if (!WinHttpQueryHeaders(request.value, WINHTTP_QUERY_CONTENT_TYPE, WINHTTP_HEADER_NAME_BY_INDEX,
			content_type, &content_size, WINHTTP_NO_HEADER_INDEX)) return Result::no_api;
		std::wstring_view mime(content_type);
		mime = mime.substr(0, mime.find(L';'));
		while (!mime.empty() && (mime.back() == L' ' || mime.back() == L'\t')) mime.remove_suffix(1);
		return CompareStringOrdinal(mime.data(), static_cast<int>(mime.size()), L"application/json", 16, TRUE) == CSTR_EQUAL
			? Result::ok : Result::no_api;
	}
	if (status == 401 || status == 403) return Result::denied;
	if (status == 429) return Result::limited;
	if (status < 400 || status == 404 || status == 405) return Result::no_api;
	return Result::failed;
}

bool save(const Attempt &attempt)
{
	CREDENTIALW entry{};
	entry.Type = CRED_TYPE_GENERIC;
	entry.TargetName = const_cast<LPWSTR>(credential_name);
	entry.UserName = const_cast<LPWSTR>(attempt.site.origin.c_str());
	entry.CredentialBlob = reinterpret_cast<LPBYTE>(const_cast<wchar_t *>(attempt.token.buffer.data()));
	entry.CredentialBlobSize = static_cast<DWORD>(std::wstring_view(attempt.token.buffer.data()).size() * sizeof(wchar_t));
	entry.Persist = CRED_PERSIST_LOCAL_MACHINE; // Current Windows user, not roaming.
	return CredWriteW(&entry, 0) != FALSE;
}

struct Dialog
{
	std::shared_ptr<Attempt> attempt;
};

void status(HWND hwnd, const wchar_t *message)
{
	SetDlgItemTextW(hwnd, IDC_SITE_STATUS, message);
}

void busy(HWND hwnd, bool value)
{
	for (const int id : {IDC_SITE_ORIGIN, IDC_SITE_TOKEN, IDC_SITE_CHECK, IDC_SITE_FORGET})
		EnableWindow(GetDlgItem(hwnd, id), !value);
}

void begin(HWND hwnd, Dialog &dialog)
{
	wchar_t origin[max_origin + 1]{};
	GetDlgItemTextW(hwnd, IDC_SITE_ORIGIN, origin, static_cast<int>(std::size(origin)));
	auto attempt = std::make_shared<Attempt>();
	if (!parse_site(origin, attempt->site))
	{
		status(hwnd, L"Введите HTTPS-адрес, например https://guild.example, без пути и параметров.");
		return;
	}
	auto &token = attempt->token.buffer;
	if (!GetDlgItemTextW(hwnd, IDC_SITE_TOKEN, token.data(), static_cast<int>(token.size())))
	{
		const Stored stored;
		if (stored.ptr && stored.ptr->UserName && stored.ptr->CredentialBlob && attempt->site.origin == stored.ptr->UserName &&
			stored.ptr->CredentialBlobSize % sizeof(wchar_t) == 0 && stored.ptr->CredentialBlobSize < sizeof(token))
			memcpy(token.data(), stored.ptr->CredentialBlob, stored.ptr->CredentialBlobSize);
	}
	if (!valid_token(token.data())) { status(hwnd, L"Введите действительный персональный токен, выданный сайтом."); return; }
	SetDlgItemTextW(hwnd, IDC_SITE_TOKEN, L"");
	if (!SetTimer(hwnd, result_timer, 100, nullptr)) { status(hwnd, L"Не удалось запустить проверку."); return; }
	dialog.attempt = attempt;
	busy(hwnd, true);
	status(hwnd, L"Проверяю токен. Данные игры не отправляются.");
	try
	{
		std::thread([attempt] {
			try { attempt->result.store(check_site(attempt->site, attempt->token.buffer.data())); }
			catch (...) { attempt->result.store(Result::failed); }
		}).detach();
	}
	catch (...)
	{
		attempt->result.store(Result::failed);
	}
}

INT_PTR CALLBACK dialog_proc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam)
{
	if (message == WM_INITDIALOG)
	{
		SetWindowLongPtrW(hwnd, DWLP_USER, lparam);
		SendDlgItemMessageW(hwnd, IDC_SITE_ORIGIN, EM_LIMITTEXT, max_origin, 0);
		SendDlgItemMessageW(hwnd, IDC_SITE_TOKEN, EM_LIMITTEXT, max_token, 0);
		const Stored stored;
		if (stored.ptr && stored.ptr->UserName)
		{
			SetDlgItemTextW(hwnd, IDC_SITE_ORIGIN, stored.ptr->UserName);
			status(hwnd, L"Токен хранится в диспетчере учётных данных Windows. Оставьте поле пустым, чтобы проверить его ещё раз.");
		}
		else status(hwnd, L"Укажите адрес API и токен. Пока доступна только проверка подключения.");
		return TRUE;
	}
	auto *dialog = reinterpret_cast<Dialog *>(GetWindowLongPtrW(hwnd, DWLP_USER));
	if (!dialog) return FALSE;
	if (message == WM_CLOSE || (message == WM_COMMAND && LOWORD(wparam) == IDCANCEL))
	{
		KillTimer(hwnd, result_timer);
		SetDlgItemTextW(hwnd, IDC_SITE_TOKEN, L"");
		EndDialog(hwnd, 0);
		return TRUE;
	}
	if (message == WM_COMMAND)
	{
		if (LOWORD(wparam) == IDC_SITE_CHECK && !dialog->attempt)
		{
			try { begin(hwnd, *dialog); }
			catch (...) { status(hwnd, L"Не удалось запустить проверку подключения."); }
			return TRUE;
		}
		if (LOWORD(wparam) == IDC_SITE_FORGET && !dialog->attempt)
		{
			const BOOL removed = CredDeleteW(credential_name, CRED_TYPE_GENERIC, 0);
			const DWORD error = removed ? ERROR_SUCCESS : GetLastError();
			SetDlgItemTextW(hwnd, IDC_SITE_TOKEN, L"");
			status(hwnd, removed || error == ERROR_NOT_FOUND ? L"Локальный токен удалён. Для отзыва токена используйте личный кабинет сайта."
				: L"Диспетчер учётных данных Windows не смог удалить токен.");
			return TRUE;
		}
	}
	if (message == WM_TIMER && wparam == result_timer && dialog->attempt)
	{
		const auto result = dialog->attempt->result.load();
		if (result == Result::pending) return TRUE;
		KillTimer(hwnd, result_timer);
		busy(hwnd, false);
		switch (result)
		{
		case Result::ok:
			status(hwnd, save(*dialog->attempt) ? L"Токен проверен и сохранён. Передача игровых данных пока не подключена."
				: L"Токен принят сайтом, но Windows не смогла безопасно его сохранить."); break;
		case Result::denied: status(hwnd, L"Сайт отклонил токен или не предоставил доступ к API."); break;
		case Result::no_api: status(hwnd, L"По этому адресу нет совместимого API синхронизации версии 1."); break;
		case Result::limited: status(hwnd, L"Сайт ограничивает частоту запросов. Повторите проверку позже."); break;
		default: status(hwnd, L"Не удалось подключиться по HTTPS. Проверьте адрес, сертификат и доступность API."); break;
		}
		dialog->attempt.reset();
		return TRUE;
	}
	return FALSE;
}
}

void openSiteSyncSettings(HWND owner)
{
	Dialog state;
	if (DialogBoxParamW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(IDD_SITE_SYNC), owner, dialog_proc, reinterpret_cast<LPARAM>(&state)) == -1)
		MessageBoxW(owner, L"Не удалось открыть настройки подключения.", L"Сайт", MB_OK | MB_ICONERROR);
}
}
