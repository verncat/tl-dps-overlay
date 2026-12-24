#pragma once

#include <charconv>
#include <cstdint>
#include <map>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace dps::site_sync_json
{
enum class Kind { null, boolean, number, string, array, object };
struct Value
{
	Kind kind = Kind::null;
	std::string text;
	std::vector<Value> items;
	std::map<std::string, Value, std::less<>> fields;
	const Value *find(std::string_view key) const
	{
		const auto it = fields.find(key);
		return it == fields.end() ? nullptr : &it->second;
	}
};

inline bool valid_utf8(std::string_view text)
{
	std::uint32_t remaining = 0, cp = 0, minimum = 0;
	for (const unsigned char ch : text)
	{
		if (remaining)
		{
			if ((ch & 0xc0) != 0x80) return false;
			cp = (cp << 6) | (ch & 0x3f);
			if (--remaining == 0 && (cp < minimum || cp > 0x10ffff || (cp >= 0xd800 && cp <= 0xdfff))) return false;
		}
		else if (ch < 0x80) continue;
		else if (ch >= 0xc2 && ch <= 0xdf) { cp = ch & 0x1f; remaining = 1; minimum = 0x80; }
		else if (ch >= 0xe0 && ch <= 0xef) { cp = ch & 0x0f; remaining = 2; minimum = 0x800; }
		else if (ch >= 0xf0 && ch <= 0xf4) { cp = ch & 7; remaining = 3; minimum = 0x10000; }
		else return false;
	}
	return remaining == 0;
}

[[noreturn]] inline void malformed() { throw std::runtime_error("Некорректный ответ JSON от сайта."); }

class Parser
{
	std::string_view source;
	std::size_t pos = 0, nodes = 0;
	static bool digit(char ch) { return ch >= '0' && ch <= '9'; }
	char peek() const { return pos < source.size() ? source[pos] : '\0'; }
	void space() { while (pos < source.size() && (peek() == ' ' || peek() == '\r' || peek() == '\n' || peek() == '\t')) ++pos; }
	bool take(char ch) { if (peek() != ch || pos == source.size()) return false; ++pos; return true; }
	void expect(char ch) { if (!take(ch)) malformed(); }
	void literal(std::string_view word) { if (source.substr(pos, word.size()) != word) malformed(); pos += word.size(); }
	std::uint32_t hex4()
	{
		std::uint32_t result = 0;
		for (int i = 0; i < 4; ++i)
		{
			const char ch = peek();
			if (digit(ch)) result = (result << 4) + (ch - '0');
			else if (ch >= 'a' && ch <= 'f') result = (result << 4) + (ch - 'a' + 10);
			else if (ch >= 'A' && ch <= 'F') result = (result << 4) + (ch - 'A' + 10);
			else malformed();
			++pos;
		}
		return result;
	}
	static void utf8(std::string &text, std::uint32_t cp)
	{
		if (cp <= 0x7f) text += static_cast<char>(cp);
		else if (cp <= 0x7ff) { text += static_cast<char>(0xc0 | (cp >> 6)); text += static_cast<char>(0x80 | (cp & 63)); }
		else if (cp <= 0xffff)
		{
			text += static_cast<char>(0xe0 | (cp >> 12)); text += static_cast<char>(0x80 | ((cp >> 6) & 63)); text += static_cast<char>(0x80 | (cp & 63));
		}
		else
		{
			text += static_cast<char>(0xf0 | (cp >> 18)); text += static_cast<char>(0x80 | ((cp >> 12) & 63));
			text += static_cast<char>(0x80 | ((cp >> 6) & 63)); text += static_cast<char>(0x80 | (cp & 63));
		}
	}
	std::string string()
	{
		expect('"');
		std::string result;
		while (pos < source.size())
		{
			const auto ch = static_cast<unsigned char>(source[pos++]);
			if (ch == '"') return result;
			if (ch < 32) malformed();
			if (ch != '\\') { result += static_cast<char>(ch); continue; }
			if (pos == source.size()) malformed();
			switch (source[pos++])
			{
			case '"': result += '"'; break;
			case '\\': result += '\\'; break;
			case '/': result += '/'; break;
			case 'b': result += '\b'; break;
			case 'f': result += '\f'; break;
			case 'n': result += '\n'; break;
			case 'r': result += '\r'; break;
			case 't': result += '\t'; break;
			case 'u':
			{
				auto cp = hex4();
				if (cp >= 0xd800 && cp <= 0xdbff)
				{
					literal("\\u");
					const auto low = hex4();
					if (low < 0xdc00 || low > 0xdfff) malformed();
					cp = 0x10000 + ((cp - 0xd800) << 10) + (low - 0xdc00);
				}
				else if (cp >= 0xdc00 && cp <= 0xdfff) malformed();
				utf8(result, cp);
				break;
			}
			default: malformed();
			}
		}
		malformed();
	}
	std::string number()
	{
		const auto begin = pos;
		take('-');
		if (!take('0')) { if (!digit(peek())) malformed(); while (digit(peek())) ++pos; }
		if (take('.')) { if (!digit(peek())) malformed(); while (digit(peek())) ++pos; }
		if (take('e') || take('E'))
		{
			if (!take('+')) take('-');
			if (!digit(peek())) malformed();
			while (digit(peek())) ++pos;
		}
		return std::string(source.substr(begin, pos - begin));
	}
	Value value(unsigned depth)
	{
		if (depth > 24 || ++nodes > 100000) malformed();
		space();
		Value result;
		switch (peek())
		{
		case '{':
			result.kind = Kind::object;
			++pos; space();
			if (!take('}'))
			{
				do
				{
					space(); auto key = string(); space(); expect(':');
					if (!result.fields.emplace(std::move(key), value(depth + 1)).second) malformed();
					space();
				} while (take(','));
				expect('}');
			}
			break;
		case '[':
			result.kind = Kind::array;
			++pos; space();
			if (!take(']'))
			{
				do { result.items.push_back(value(depth + 1)); space(); } while (take(','));
				expect(']');
			}
			break;
		case '"': result.kind = Kind::string; result.text = string(); break;
		case 'n': literal("null"); break;
		case 't': literal("true"); result.kind = Kind::boolean; result.text = "true"; break;
		case 'f': literal("false"); result.kind = Kind::boolean; result.text = "false"; break;
		default: result.kind = Kind::number; result.text = number(); break;
		}
		return result;
	}
public:
	explicit Parser(std::string_view input) : source(input) {}
	Value parse()
	{
		if (!valid_utf8(source)) malformed();
		auto root = value(0);
		space();
		if (pos != source.size()) malformed();
		return root;
	}
};

inline std::string quote(std::string_view input)
{
	if (!valid_utf8(input) || input.find('\0') != std::string_view::npos) throw std::runtime_error("Некорректный текст UTF-8 в локальной записи.");
	constexpr char hex[] = "0123456789abcdef";
	std::string result = "\"";
	for (const unsigned char ch : input)
	{
		if (ch == '"' || ch == '\\') { result += '\\'; result += static_cast<char>(ch); }
		else if (ch < 0x20) { result += "\\u00"; result += hex[ch >> 4]; result += hex[ch & 15]; }
		else result += static_cast<char>(ch);
	}
	result += '"';
	return result;
}

inline bool uint64(std::string_view source, std::uint64_t &result)
{
	if (source.empty() || (source.size() > 1 && source.front() == '0')) return false;
	const auto parsed = std::from_chars(source.data(), source.data() + source.size(), result);
	return parsed.ec == std::errc{} && parsed.ptr == source.data() + source.size();
}

inline const Value &require(const Value &object, std::string_view key, Kind kind)
{
	const auto *value = object.find(key);
	if (object.kind != Kind::object || !value || value->kind != kind) malformed();
	return *value;
}
}
