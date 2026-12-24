#include "history.h"
#include "site_sync_json.h"
#include "site_sync_wire.h"

#include <iostream>
#include <stdexcept>

namespace
{
void check(bool condition, const char *description)
{
	if (!condition) throw std::runtime_error(description);
}

template<class Function> void rejects(Function f, const char *description)
{
	try { f(); }
	catch (const std::runtime_error &) { return; }
	throw std::runtime_error(description);
}
}

int main()
{
	try
	{
		using namespace dps;
		using namespace dps::site_sync_wire;
		using namespace dps::site_sync_json;
		const auto context = parse_context(R"({
  "account_id":"acct_test", "expires_at_ms":1890000000000,
  "scopes":["sync:read","sync:write"],
  "spaces":[
    {"space_id":"personal","label":"Личное","read_datasets":["battles","party","q_failures"],"write_datasets":["battles","party","q_failures"],"delete_datasets":[]},
    {"space_id":"65a1e2b9-7c76-4350-9958-e943c54f6d57","label":"Тестовая гильдия","read_datasets":["guild"],"write_datasets":["guild"],"delete_datasets":[]},
    {"space_id":"another-site-space","label":"Other","write_datasets":["guild"]}
  ],
  "limits":{"max_body_bytes":8388608,"max_operations":32,"max_page_groups":100}
})");
		check(context.account_id == "acct_test" && context.spaces.size() == 2 && context.spaces[0].write_q && !context.spaces[0].write_guild &&
			!context.spaces[1].write_q && context.spaces[1].write_guild && context.max_operations == 32 && context.max_body_bytes == 8388608,
			"Context did not expose only writable, correctly scoped spaces");
		rejects([] { parse_context(R"({"account_id":"bad","account_id":"dup"})"); }, "Duplicate response key accepted");
		rejects([] { parse_context("<html>"); }, "HTML context accepted");
		rejects([] { Parser(R"("\ud801")").parse(); }, "Unpaired surrogate accepted");
		check(Parser(R"("\ud83c\udfab")").parse().text == "\xf0\x9f\x8e\xab", "Valid surrogate pair not combined");
		const auto payload = siteSyncGuildData({1, 1700100000123, {{"char:9007199254740993", "Лира\"\n", 9223372036854775807ULL, 2, true, 0, 7, 4}}});
		const std::vector<SiteSyncOperation> operations{{"4d7b5151-77e5-4e31-a8c0-ed746c341e43", "guild", payload}};
		const auto body = Parser(encode_push(context, context.spaces[1], operations)).parse();
		const auto &operation = require(body, "operations", Kind::array).items[0];
		check(require(operation, "base_revision", Kind::string).text == "0", "Put base revision is not zero");
		const auto &member = require(require(operation, "data", Kind::object), "members", Kind::array).items[0];
		check(require(member, "contribution", Kind::string).text == "9223372036854775807" && require(member, "name", Kind::string).text == "Лира\"\n" &&
			require(member, "last_activity_at_ms", Kind::null).text.empty() && require(member, "weapons", Kind::array).items[0].text == "4", "Guild data lost precision, escaping, nullable values or canonical order");
		rejects([&] { encode_push(context, context.spaces[0], operations); }, "Guild data encoded for personal space");
		auto tiny_context = context;
		tiny_context.max_body_bytes = payload.size() + 1;
		rejects([&] { encode_push(tiny_context, tiny_context.spaces[1], operations); }, "Did not account for envelope size in upload limit");
		const auto q = Parser(siteSyncQData({1700100000450, "char:101", "#101", 18446744073709551615ULL, 0, 42, 0, 8})).parse();
		check(require(q, "attack_skill_id", Kind::string).text == "18446744073709551615" && require(q, "battle_id", Kind::null).text.empty() &&
			require(q, "name", Kind::null).text.empty() && require(q, "weapons", Kind::array).items[0].text == "8", "Q details missing or incorrectly disclosed");
		rejects([] { siteSyncQData({1700100000450, "entity:17@1:1"}); }, "Transient character allowed in manual Q upload");
		const auto result = [&](std::string status, std::string more, std::string id = "4d7b5151-77e5-4e31-a8c0-ed746c341e43") {
			return parse_push("{\"results\":[{\"index\":0,\"dataset\":\"guild\",\"id\":" + quote(id) + ",\"status\":" + quote(status) + ',' + more + "}]}", operations).at(0);
		};
		check(result("applied", R"("revision":"1")").status == "applied" && result("created", R"("revision":"1")").status == "applied" &&
			result("unchanged", R"("revision":"1")").status == "unchanged", "First or stable repeat acceptance lost");
		check(result("rejected", R"("code":"invalid_data","field":"/data/members/0")").code == "invalid_data" &&
			result("retry", R"("code":"temporarily_unavailable","retry_after_ms":1200)").retry_after_ms == 1200 &&
			result("conflict", R"("code":"deleted_group","revision":"2")").code == "deleted_group", "Per-group failure treated as success");
		rejects([&] { result("applied", R"("revision":"0")"); }, "Invalid applied revision accepted");
		rejects([&] { result("applied", R"("revision":"1")", "4d7b5151-77e5-4e31-a8c0-ed746c341e44"); }, "Acceptance for another group was trusted");
		rejects([&] { parse_push(R"({"results":[]})", operations); }, "Missing group result treated as success");
		std::cout << "Offline site context, HTTPS payload shape and push acceptance tests passed\n";
	} catch (const std::exception &error)
	{
		std::cerr << error.what() << '\n';
		return 1;
	}
}
