#include "site_sync.h"
#include "site_sync_json.h"
#include "site_sync_wire.h"
#include "history.h"
#include "resource.h"

#include <wincred.h>
#include <winhttp.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <iterator>
#include <limits>
#include <set>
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
constexpr wchar_t fixed_origin[] = L"https://shangri-la.puvus.org";
constexpr std::size_t max_response = 1024 * 1024;
constexpr std::uint64_t max_timestamp = 253402300799999ULL;

struct Secret
{
	std::array<wchar_t, max_token + 1> buffer{};
	Secret() = default;
	Secret(const Secret &) = delete;
	Secret &operator=(const Secret &) = delete;
	~Secret() { SecureZeroMemory(buffer.data(), sizeof(buffer)); }
};

}

struct SiteSyncAuthorization
{
	Secret token;
	std::string account_id;
};

namespace
{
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

using namespace site_sync_json;

struct Response
{
	DWORD status = 0;
	bool version_ok = false, json = false;
	std::uint64_t retry_after_seconds = 0;
	std::string body;
};

[[noreturn]] void network_error()
{
	throw std::runtime_error("Не удалось связаться с сайтом по HTTPS. Проверьте соединение и повторите вручную.");
}

std::wstring_view trim(std::wstring_view value)
{
	while (!value.empty() && (value.front() == L' ' || value.front() == L'\t')) value.remove_prefix(1);
	while (!value.empty() && (value.back() == L' ' || value.back() == L'\t')) value.remove_suffix(1);
	return value;
}

Response request_site(const Site &site, std::wstring_view token, const wchar_t *verb, const wchar_t *path, std::string_view body = {})
{
	const WebHandle session{WinHttpOpen(L"TL-DPS-Overlay/1", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
		WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0)};
	if (!session.value || !WinHttpSetTimeouts(session.value, 5000, 5000, 15000, 10000)) network_error();
	DWORD protocols = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2 | WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_3;
	if (!WinHttpSetOption(session.value, WINHTTP_OPTION_SECURE_PROTOCOLS, &protocols, sizeof(protocols)))
	{
		protocols = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2;
		if (!WinHttpSetOption(session.value, WINHTTP_OPTION_SECURE_PROTOCOLS, &protocols, sizeof(protocols))) network_error();
	}
	const WebHandle connection{WinHttpConnect(session.value, site.host.c_str(), site.port, 0)};
	if (!connection.value) network_error();
	const WebHandle request{WinHttpOpenRequest(connection.value, verb, path, nullptr,
		WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE)};
	DWORD disabled = WINHTTP_DISABLE_REDIRECTS | WINHTTP_DISABLE_COOKIES | WINHTTP_DISABLE_AUTHENTICATION;
	if (!request.value || !WinHttpSetOption(request.value, WINHTTP_OPTION_DISABLE_FEATURE, &disabled, sizeof(disabled))) network_error();
	constexpr std::wstring_view prefix = L"Accept: application/json\r\nCache-Control: no-store\r\nAuthorization: Bearer ";
	constexpr std::wstring_view json_header = L"\r\nContent-Type: application/json";
	std::array<wchar_t, prefix.size() + max_token + json_header.size()> header{};
	auto cursor = std::copy(prefix.begin(), prefix.end(), header.begin());
	cursor = std::copy(token.begin(), token.end(), cursor);
	if (!body.empty()) cursor = std::copy(json_header.begin(), json_header.end(), cursor);
	const auto sent = WinHttpSendRequest(request.value, header.data(), static_cast<DWORD>(cursor - header.begin()),
		body.empty() ? WINHTTP_NO_REQUEST_DATA : const_cast<char *>(body.data()), static_cast<DWORD>(body.size()), static_cast<DWORD>(body.size()), 0);
	SecureZeroMemory(header.data(), sizeof(header));
	if (!sent || !WinHttpReceiveResponse(request.value, nullptr)) network_error();
	Response response;
	DWORD size = sizeof(response.status);
	if (!WinHttpQueryHeaders(request.value, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX,
		&response.status, &size, WINHTTP_NO_HEADER_INDEX)) network_error();
	if (response.status == 429 || response.status == 503)
	{
		wchar_t retry[32]{};
		size = sizeof(retry);
		if (WinHttpQueryHeaders(request.value, WINHTTP_QUERY_CUSTOM, L"Retry-After", retry, &size, WINHTTP_NO_HEADER_INDEX))
		{
			const auto raw = trim(retry);
			for (const wchar_t ch : raw)
			{
				if (ch < L'0' || ch > L'9' || response.retry_after_seconds > 864000)
				{
					response.retry_after_seconds = 0;
					break;
				}
				response.retry_after_seconds = response.retry_after_seconds * 10 + (ch - L'0');
			}
		}
	}
	if (response.status != 200) return response;
	wchar_t marker[16]{};
	size = sizeof(marker);
	response.version_ok = WinHttpQueryHeaders(request.value, WINHTTP_QUERY_CUSTOM, L"X-TL-Sync-Version", marker, &size,
		WINHTTP_NO_HEADER_INDEX) && trim(marker) == L"1";
	wchar_t content_type[128]{};
	size = sizeof(content_type);
	if (WinHttpQueryHeaders(request.value, WINHTTP_QUERY_CONTENT_TYPE, WINHTTP_HEADER_NAME_BY_INDEX,
		content_type, &size, WINHTTP_NO_HEADER_INDEX))
	{
		std::wstring_view mime(content_type);
		mime = trim(mime.substr(0, mime.find(L';')));
		response.json = CompareStringOrdinal(mime.data(), static_cast<int>(mime.size()), L"application/json", 16, TRUE) == CSTR_EQUAL;
	}
	if (!response.json) return response;
	const auto start = GetTickCount64();
	char block[16384];
	for (;;)
	{
		DWORD received = 0;
		if (GetTickCount64() - start > 30000 || !WinHttpReadData(request.value, block, sizeof(block), &received)) network_error();
		if (!received) break;
		if (response.body.size() + received > max_response) throw std::runtime_error("Слишком большой ответ API сайта.");
		response.body.append(block, received);
	}
	return response;
}

bool canonical_uuid(std::string_view uuid)
{
	if (uuid.size() != 36) return false;
	for (std::size_t i = 0; i < uuid.size(); ++i)
	{
		const char c = uuid[i];
		if (i == 8 || i == 13 || i == 18 || i == 23) { if (c != '-') return false; }
		else if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
	}
	return true;
}

std::uint64_t api_uint(const Value &object, std::string_view key)
{
	std::uint64_t value = 0;
	if (!uint64(require(object, key, Kind::number).text, value)) malformed();
	return value;
}

bool includes(const Value &object, std::string_view key, std::string_view needle)
{
	bool found = false;
	for (const auto &item : require(object, key, Kind::array).items)
	{
		if (item.kind != Kind::string) malformed();
		if (item.text == needle) found = true;
	}
	return found;
}

bool bounded_text(std::string_view text, std::size_t limit)
{
	return text.size() <= limit && text.find('\0') == std::string_view::npos;
}

SiteSyncContext decode_context(std::string_view body)
{
	const auto value = Parser(body).parse();
	SiteSyncContext context;
	context.account_id = require(value, "account_id", Kind::string).text;
	if (context.account_id.empty() || !bounded_text(context.account_id, 256)) malformed();
	const auto expiry = api_uint(value, "expires_at_ms");
	if (!expiry || expiry > max_timestamp) malformed();
	const bool write = includes(value, "scopes", "sync:write");
	const auto &limits = require(value, "limits", Kind::object);
	const auto bytes = api_uint(limits, "max_body_bytes");
	const auto ops = api_uint(limits, "max_operations");
	if (!bytes || !ops) malformed();
	// Never exceed v1 client memory limits even if a server advertises more.
	context.max_body_bytes = static_cast<std::size_t>((std::min)(bytes, std::uint64_t{8388608}));
	context.max_operations = static_cast<std::size_t>((std::min)(ops, std::uint64_t{32}));
	std::set<std::string> seen;
	for (const auto &item : require(value, "spaces", Kind::array).items)
	{
		SiteSyncSpace space;
		space.id = require(item, "space_id", Kind::string).text;
		space.label = require(item, "label", Kind::string).text;
		if (!bounded_text(space.label, 320) || !seen.insert(space.id).second) malformed();
		const bool guild = includes(item, "write_datasets", "guild"), q = includes(item, "write_datasets", "q_failures");
		space.write_guild = write && guild && canonical_uuid(space.id);
		space.write_q = write && q && space.id == "personal";
		if (space.write_guild || space.write_q) context.spaces.push_back(std::move(space));
	}
	return context;
}

void require_http_success(const Response &response, bool context)
{
	if (response.status == 200)
	{
		if (!response.json || (context && !response.version_ok)) throw std::runtime_error("Сайт не вернул совместимый ответ API v1.");
		return;
	}
	const auto status = response.status;
	if (status == 401) throw std::runtime_error("Сайт не принял токен. Проверьте или замените его в разделе «Сайт…».");
	if (status == 403) throw std::runtime_error("У токена нет прав на эту операцию (HTTP 403).");
	if (status == 404) throw std::runtime_error(context ? "API синхронизации не найдено (HTTP 404)." : "Пространство для выгрузки недоступно (HTTP 404).");
	if (status == 413) throw std::runtime_error("Пакет превышает лимит сайта (HTTP 413).");
	if (status == 429 || status == 503)
	{
		std::string message = status == 429 ? "Сайт ограничил частоту запросов (HTTP 429)." : "Сайт временно недоступен (HTTP 503).";
		if (response.retry_after_seconds) message += " Повторите вручную не раньше чем через " + std::to_string(response.retry_after_seconds) + " с.";
		throw std::runtime_error(message);
	}
	if (status >= 300 && status < 400) throw std::runtime_error("API перенаправило запрос. Токен не отправлен на другой адрес.");
	throw std::runtime_error("Сайт не подтвердил операцию (HTTP " + std::to_string(status) + ").");
}

Result check_site(const Site &site, std::wstring_view token)
{
	const auto response = request_site(site, token, L"GET", L"/api/v1/sync/context");
	if (response.status == 200)
	{
		if (!response.json || !response.version_ok) return Result::no_api;
		try { (void)site_sync_wire::parse_context(response.body); }
		catch (const std::runtime_error &) { return Result::no_api; }
		return Result::ok;
	}
	if (response.status == 401 || response.status == 403) return Result::denied;
	if (response.status == 429) return Result::limited;
	if (response.status < 400 || response.status == 404 || response.status == 405) return Result::no_api;
	return Result::failed;
}

bool same_origin(const Site &a, const Site &b)
{
	return a.port == b.port && CompareStringOrdinal(a.host.c_str(), -1, b.host.c_str(), -1, TRUE) == CSTR_EQUAL;
}

bool read_secret(const Site &site, Secret &secret)
{
	const Stored stored;
	Site bound;
	if (!stored.ptr || !stored.ptr->UserName || !stored.ptr->CredentialBlob ||
		!parse_site(stored.ptr->UserName, bound) || !same_origin(site, bound) ||
		stored.ptr->CredentialBlobSize % sizeof(wchar_t) || stored.ptr->CredentialBlobSize >= sizeof(secret.buffer)) return false;
	const auto length = stored.ptr->CredentialBlobSize / sizeof(wchar_t);
	memcpy(secret.buffer.data(), stored.ptr->CredentialBlob, stored.ptr->CredentialBlobSize);
	return valid_token(std::wstring_view(secret.buffer.data(), length));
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
		if (!read_secret(attempt->site, attempt->token)) SecureZeroMemory(token.data(), sizeof(token));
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
		else
		{
			SetDlgItemTextW(hwnd, IDC_SITE_ORIGIN, fixed_origin);
			status(hwnd, L"Введите токен сайта. Сохранение токена не отправляет игровые данные.");
		}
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
			status(hwnd, save(*dialog->attempt) ? L"Токен проверен и сохранён. Игровые данные не отправлялись."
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

namespace
{
std::string nullable_id(std::uint64_t id)
{
	return id ? quote(std::to_string(id)) : "null";
}

std::string weapon_pair(std::uint8_t first, std::uint8_t second)
{
	if (first > 9) first = 0;
	if (second > 9) second = 0;
	if (second && (!first || second < first)) std::swap(first, second);
	const auto weapon = [](std::uint8_t id) { return id ? std::to_string(id) : std::string("null"); };
	return '[' + weapon(first) + ',' + weapon(second) + ']';
}

bool valid_character(std::string_view id)
{
	std::uint64_t number = 0;
	return id.starts_with("char:") && uint64(id.substr(5), number) && number;
}

bool valid_ms(std::int64_t value)
{
	return value >= 0 && static_cast<std::uint64_t>(value) <= max_timestamp;
}

std::vector<SiteSyncPutResult> decode_push(std::string_view body, const std::vector<SiteSyncOperation> &operations)
{
	const auto root = Parser(body).parse();
	const auto &response = require(root, "results", Kind::array).items;
	if (response.size() != operations.size()) malformed();
	std::vector<SiteSyncPutResult> results;
	results.reserve(response.size());
	for (std::size_t i = 0; i < response.size(); ++i)
	{
		const auto &row = response[i];
		const auto &operation = operations[i];
		SiteSyncPutResult result;
		result.id = require(row, "id", Kind::string).text;
		result.dataset = require(row, "dataset", Kind::string).text;
		result.status = require(row, "status", Kind::string).text;
		if (api_uint(row, "index") != i || result.id != operation.id || result.dataset != operation.dataset) malformed();
		if (result.status == "created") result.status = "applied";
		if (result.status == "applied" || result.status == "unchanged")
		{
			result.revision = require(row, "revision", Kind::string).text;
			if (result.revision != "1" || row.find("code")) malformed();
		}
		else if (result.status == "conflict" || result.status == "rejected" || result.status == "retry")
		{
			const auto &code = require(row, "code", Kind::string).text;
			// Never surface arbitrary fields supplied by the site; they may
			// contain names, echoed request payload, or other sensitive data.
			if (code == "immutable_group" || code == "deleted_group" || code == "dataset_forbidden" ||
				code == "invalid_data" || code == "group_too_large" || code == "not_found" || code == "temporarily_unavailable")
				result.code = code;
			else result.code = "unknown_error";
			if (result.status == "conflict")
			{
				result.revision = require(row, "revision", Kind::string).text;
				if ((code == "immutable_group" && result.revision != "1") || (code == "deleted_group" && result.revision != "2") ||
					(result.revision != "1" && result.revision != "2")) malformed();
			}
			if (row.find("retry_after_ms")) result.retry_after_ms = api_uint(row, "retry_after_ms");
		}
		else malformed();
		results.push_back(std::move(result));
	}
	return results;
}
}

namespace site_sync_wire
{
SiteSyncContext parse_context(std::string_view body)
{
	return decode_context(body);
}

std::vector<SiteSyncPutResult> parse_push(std::string_view body, const std::vector<SiteSyncOperation> &operations)
{
	return decode_push(body, operations);
}

std::string encode_push(const SiteSyncContext &context, const SiteSyncSpace &space, const std::vector<SiteSyncOperation> &operations)
{
	if (operations.size() > context.max_operations || operations.size() > 32)
		throw std::runtime_error("Слишком много групп в одном запросе.");
	std::set<std::pair<std::string, std::string>> seen;
	std::string body = "{\"operations\":[";
	for (const auto &op : operations)
	{
		if ((op.dataset != "guild" || !space.write_guild) && (op.dataset != "q_failures" || !space.write_q))
			throw std::runtime_error("Набор не разрешён в этом пространстве.");
		if (!canonical_uuid(op.id) || !seen.emplace(op.dataset, op.id).second)
			throw std::runtime_error("Некорректный или повторяющийся UUID группы.");
		if (op.data_json.size() > context.max_body_bytes || op.data_json.size() > 8388608)
			throw std::runtime_error("Группа не помещается в лимит сайта.");
		if (Parser(op.data_json).parse().kind != Kind::object) throw std::runtime_error("Некорректная локальная группа для отправки.");
		if (body.back() != '[') body += ',';
		body += "{\"op\":\"put\",\"dataset\":" + quote(op.dataset) + ",\"id\":" + quote(op.id) + ",\"base_revision\":\"0\",\"data\":" + op.data_json + '}';
		if (body.size() + 2 > context.max_body_bytes || body.size() + 2 > 8388608)
			throw std::runtime_error("Пакет не помещается в лимит сайта.");
	}
	body += "]}";
	return body;
}
}

SiteSyncContext getSiteSyncContext()
{
	Site site;
	if (!parse_site(fixed_origin, site)) throw std::runtime_error("Некорректный адрес синхронизации.");
	auto authorization = std::make_shared<SiteSyncAuthorization>();
	if (!read_secret(site, authorization->token))
		throw std::runtime_error("Сначала проверьте и сохраните токен https://shangri-la.puvus.org в разделе «Сайт…».");
	const auto response = request_site(site, authorization->token.buffer.data(), L"GET", L"/api/v1/sync/context");
	require_http_success(response, true);
	auto context = site_sync_wire::parse_context(response.body);
	authorization->account_id = context.account_id;
	context.authorization = std::move(authorization);
	return context;
}

std::vector<SiteSyncPutResult> pushSiteSync(const SiteSyncContext &context, std::string_view space_id,
	const std::vector<SiteSyncOperation> &operations)
{
	if (!context.authorization || context.authorization->account_id != context.account_id)
		throw std::runtime_error("Нет проверенного контекста сайта.");
	if (space_id != "personal" && !canonical_uuid(space_id)) throw std::runtime_error("Некорректное пространство сайта.");
	const auto space = std::find_if(context.spaces.begin(), context.spaces.end(), [&](const auto &s) { return s.id == space_id; });
	if (space == context.spaces.end()) throw std::runtime_error("Пространство недоступно для выгрузки.");
	if (operations.empty()) return {};
	const auto body = site_sync_wire::encode_push(context, *space, operations);
	Site site;
	Secret current;
	if (!parse_site(fixed_origin, site) || !read_secret(site, current) || current.buffer != context.authorization->token.buffer)
		throw std::runtime_error("Токен сменился или был удалён. Начните отправку заново.");
	// Use the very credential used to obtain this account context, not a
	// fresh lookup at send time. A new Windows credential cannot retarget it.
	const auto path = L"/api/v1/sync/spaces/" + std::wstring(space_id.begin(), space_id.end()) + L"/push";
	const auto response = request_site(site, context.authorization->token.buffer.data(), L"POST", path.c_str(), body);
	require_http_success(response, false);
	return site_sync_wire::parse_push(response.body, operations);
}

std::string siteSyncGuildData(const HistoryGuildSnapshot &snapshot)
{
	if (!valid_ms(snapshot.recorded_at) || snapshot.members.size() > 4096)
		throw std::runtime_error("Некорректная дата или слишком большой снимок гильдии.");
	std::set<std::string_view> ids;
	std::string body = "{\"recorded_at_ms\":" + std::to_string(snapshot.recorded_at) + ",\"members\":[";
	for (const auto &member : snapshot.members)
	{
		if (!valid_character(member.participant_id) || !ids.insert(member.participant_id).second || member.name.empty() || !bounded_text(member.name, 320) ||
			member.contribution > static_cast<std::uint64_t>((std::numeric_limits<std::int64_t>::max)()) ||
			member.activity_points > static_cast<std::uint64_t>((std::numeric_limits<std::int64_t>::max)()) || !valid_ms(member.last_activity_ms))
			throw std::runtime_error("В снимке гильдии есть некорректная строка.");
		if (body.back() != '[') body += ',';
		body += "{\"participant_id\":" + quote(member.participant_id) + ",\"name\":" + quote(member.name) +
			",\"contribution\":" + quote(std::to_string(member.contribution)) + ",\"activity_points\":" + quote(std::to_string(member.activity_points)) +
			",\"online\":" + (member.online ? "true" : "false") + ",\"last_activity_at_ms\":" +
			(member.last_activity_ms ? std::to_string(member.last_activity_ms) : "null") +
			",\"weapons\":" + weapon_pair(member.first_weapon, member.second_weapon) + '}';
	}
	return body + "]}";
}

std::string siteSyncQData(const HistoryQFailure &failure, std::string_view battle_uuid)
{
	if (!valid_character(failure.participant_id)) throw std::runtime_error("Выгружаются только события Q с известным постоянным ID персонажа.");
	if (!valid_ms(failure.occurred_at) || !bounded_text(failure.name, 320) || (!battle_uuid.empty() && !canonical_uuid(battle_uuid)))
		throw std::runtime_error("Некорректное локальное событие Q.");
	const bool nickname = !failure.name.empty() && failure.name != ('#' + failure.participant_id.substr(5));
	return "{\"occurred_at_ms\":" + std::to_string(failure.occurred_at) + ",\"participant_id\":" + quote(failure.participant_id) +
		",\"name\":" + (nickname ? quote(failure.name) : "null") + ",\"attack_skill_id\":" + nullable_id(failure.attack_skill_id) +
		",\"attack_entity_id\":" + nullable_id(failure.attack_entity_id) + ",\"attack_cast_id\":" + nullable_id(failure.attack_cast_id) +
		",\"weapons\":" + weapon_pair(failure.first_weapon, failure.second_weapon) + ",\"battle_id\":" +
		(battle_uuid.empty() ? "null" : quote(battle_uuid)) + '}';
}

void openSiteSyncSettings(HWND owner)
{
	Dialog state;
	if (DialogBoxParamW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(IDD_SITE_SYNC), owner, dialog_proc, reinterpret_cast<LPARAM>(&state)) == -1)
		MessageBoxW(owner, L"Не удалось открыть настройки подключения.", L"Сайт", MB_OK | MB_ICONERROR);
}
}
