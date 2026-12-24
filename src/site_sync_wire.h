#pragma once

#include "site_sync.h"

namespace dps::site_sync_wire
{
// Pure helpers shared by the WinHTTP transport and the offline contract tests.
SiteSyncContext parse_context(std::string_view body);
std::string encode_push(const SiteSyncContext &context, const SiteSyncSpace &space, const std::vector<SiteSyncOperation> &operations);
std::vector<SiteSyncPutResult> parse_push(std::string_view body, const std::vector<SiteSyncOperation> &operations);
}
