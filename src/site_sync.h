#pragma once

#include <windows.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace dps
{
void openSiteSyncSettings(HWND owner);

struct HistoryGuildSnapshot;
struct HistoryQFailure;
struct SiteSyncAuthorization;

struct SiteSyncSpace
{
	std::string id, label;
	bool write_guild = false, write_q = false;
};

struct SiteSyncOperation
{
	std::string id, dataset, data_json;
};

struct SiteSyncPutResult
{
	std::string id, dataset, status, code, revision;
	std::uint64_t retry_after_ms = 0;
};

struct SiteSyncContext
{
	std::string account_id;
	std::vector<SiteSyncSpace> spaces;
	std::size_t max_body_bytes = 0, max_operations = 0;
private:
	std::shared_ptr<const SiteSyncAuthorization> authorization;
	friend SiteSyncContext getSiteSyncContext();
	friend std::vector<SiteSyncPutResult> pushSiteSync(const SiteSyncContext &, std::string_view, const std::vector<SiteSyncOperation> &);
};

// Synchronous, intended for a worker. For the manual upload, credentials are
// bound to the Shangri-La origin and validated context/account. Never log the
// credential, request payload, or raw server response. Errors are safe UTF-8.
SiteSyncContext getSiteSyncContext();
std::vector<SiteSyncPutResult> pushSiteSync(const SiteSyncContext &context, std::string_view space_id,
	const std::vector<SiteSyncOperation> &operations);
std::string siteSyncGuildData(const HistoryGuildSnapshot &snapshot);
std::string siteSyncQData(const HistoryQFailure &failure, std::string_view battle_uuid = {});
}
