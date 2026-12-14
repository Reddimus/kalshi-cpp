#include "json_nulls.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace kalshi::detail {

namespace {

[[nodiscard]] constexpr bool is_json_space(char ch) noexcept {
	return ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r';
}

[[nodiscard]] constexpr int hex_digit(char ch) noexcept {
	if (ch >= '0' && ch <= '9') {
		return ch - '0';
	}
	if (ch >= 'a' && ch <= 'f') {
		return 10 + (ch - 'a');
	}
	if (ch >= 'A' && ch <= 'F') {
		return 10 + (ch - 'A');
	}
	return -1;
}

[[nodiscard]] bool parse_hex4(std::string_view text, std::size_t pos, std::uint32_t& out) noexcept {
	if (pos + 4 > text.size()) {
		return false;
	}
	std::uint32_t value = 0;
	for (std::size_t k = 0; k < 4; ++k) {
		const int digit = hex_digit(text[pos + k]);
		if (digit < 0) {
			return false;
		}
		value = (value << 4U) | static_cast<std::uint32_t>(digit);
	}
	out = value;
	return true;
}

void append_utf8(std::string& out, std::uint32_t codepoint) {
	if (codepoint <= 0x7FU) {
		out.push_back(static_cast<char>(codepoint));
	} else if (codepoint <= 0x7FFU) {
		out.push_back(static_cast<char>(0xC0U | (codepoint >> 6U)));
		out.push_back(static_cast<char>(0x80U | (codepoint & 0x3FU)));
	} else if (codepoint <= 0xFFFFU) {
		out.push_back(static_cast<char>(0xE0U | (codepoint >> 12U)));
		out.push_back(static_cast<char>(0x80U | ((codepoint >> 6U) & 0x3FU)));
		out.push_back(static_cast<char>(0x80U | (codepoint & 0x3FU)));
	} else if (codepoint <= 0x10FFFFU) {
		out.push_back(static_cast<char>(0xF0U | (codepoint >> 18U)));
		out.push_back(static_cast<char>(0x80U | ((codepoint >> 12U) & 0x3FU)));
		out.push_back(static_cast<char>(0x80U | ((codepoint >> 6U) & 0x3FU)));
		out.push_back(static_cast<char>(0x80U | (codepoint & 0x3FU)));
	}
}

/// Decodes a quoted JSON key for path comparison, borrowing directly when no
/// escape is present.
[[nodiscard]] std::string_view decode_json_key(std::string_view quoted_key, std::string& scratch) {
	if (quoted_key.size() < 2 || quoted_key.front() != '"' || quoted_key.back() != '"') {
		return {};
	}
	const std::string_view inner = quoted_key.substr(1, quoted_key.size() - 2);
	if (inner.find('\\') == std::string_view::npos) {
		return inner;
	}
	scratch.clear();
	scratch.reserve(inner.size());
	for (std::size_t idx = 0; idx < inner.size(); ++idx) {
		if (inner[idx] != '\\' || idx + 1 >= inner.size()) {
			scratch.push_back(inner[idx]);
			continue;
		}
		const char escaped = inner[++idx];
		switch (escaped) {
			case '"':
			case '\\':
			case '/':
				scratch.push_back(escaped);
				break;
			case 'b':
				scratch.push_back('\b');
				break;
			case 'f':
				scratch.push_back('\f');
				break;
			case 'n':
				scratch.push_back('\n');
				break;
			case 'r':
				scratch.push_back('\r');
				break;
			case 't':
				scratch.push_back('\t');
				break;
			case 'u': {
				std::uint32_t code = 0;
				if (!parse_hex4(inner, idx + 1, code)) {
					scratch.push_back(escaped);
					break;
				}
				idx += 4;
				if (code >= 0xD800U && code <= 0xDBFFU && idx + 2 < inner.size() &&
					inner[idx + 1] == '\\' && inner[idx + 2] == 'u') {
					std::uint32_t low = 0;
					if (parse_hex4(inner, idx + 3, low) && low >= 0xDC00U && low <= 0xDFFFU) {
						idx += 6;
						code = 0x10000U + (((code - 0xD800U) << 10U) | (low - 0xDC00U));
					}
				}
				append_utf8(scratch, code);
				break;
			}
			default:
				scratch.push_back(escaped);
				break;
		}
	}
	return scratch;
}

[[nodiscard]] std::size_t pattern_segment_count(std::string_view pattern) noexcept {
	if (pattern.empty()) {
		return 0;
	}
	std::size_t count = 1;
	for (const char ch : pattern) {
		if (ch == '.') {
			++count;
		}
	}
	return count;
}

[[nodiscard]] bool matches_pattern(const std::vector<std::string>& prefix,
								   std::string_view leaf_key, std::string_view pattern) noexcept {
	if (pattern.empty()) {
		return false;
	}
	std::size_t pos = 0;
	for (const std::string& segment : prefix) {
		const std::size_t dot = pattern.find('.', pos);
		if (dot == std::string_view::npos) {
			return false;
		}
		const std::string_view expected(pattern.data() + pos, dot - pos);
		if (expected != "*" && expected != segment) {
			return false;
		}
		pos = dot + 1;
	}
	const std::string_view expected_leaf(pattern.data() + pos, pattern.size() - pos);
	if (expected_leaf.find('.') != std::string_view::npos) {
		return false;
	}
	return expected_leaf == "*" || expected_leaf == leaf_key;
}

[[nodiscard]] bool matches_any_pattern(const std::vector<std::string>& prefix,
									   std::string_view leaf_key,
									   std::span<const std::string_view> preserve_paths) noexcept {
	for (const std::string_view pattern : preserve_paths) {
		if (matches_pattern(prefix, leaf_key, pattern)) {
			return true;
		}
	}
	return false;
}

} // namespace

std::string strip_null_members(std::string_view json,
							   std::span<const std::string_view> preserve_paths) {
	struct Frame {
		bool object{false};
		bool expect_key{false};
		bool incremented_depth{false};
		bool pushed_to_stack{false};
		std::size_t kept{0};
	};
	std::size_t max_preserve_depth = 0;
	for (const std::string_view pattern : preserve_paths) {
		max_preserve_depth = std::max(max_preserve_depth, pattern_segment_count(pattern));
	}

	std::vector<Frame> frames;
	std::vector<std::string> key_stack;
	if (max_preserve_depth > 1) {
		key_stack.reserve(max_preserve_depth - 1);
	}
	std::string key_scratch;
	std::size_t key_depth = 0;
	std::string out;
	out.reserve(json.size());
	std::size_t i = 0;

	const auto skip_space = [&] {
		while (i < json.size() && is_json_space(json[i])) {
			++i;
		}
	};
	// Returns the string token starting at json[i] (a quote) and advances past it.
	const auto string_token = [&] {
		const std::size_t start = i++;
		while (i < json.size() && json[i] != '"') {
			i += json[i] == '\\' ? 2 : 1;
		}
		i = std::min(i + 1, json.size());
		return json.substr(start, i - start);
	};
	const auto pop_active_key = [&](Frame& frame) {
		if (frame.incremented_depth) {
			if (key_depth > 0) {
				--key_depth;
			}
			frame.incremented_depth = false;
		}
		if (frame.pushed_to_stack) {
			if (!key_stack.empty()) {
				key_stack.pop_back();
			}
			frame.pushed_to_stack = false;
		}
	};
	// After a value ends inside an object, the next token is a key.
	const auto value_done = [&] {
		if (!frames.empty() && frames.back().object) {
			pop_active_key(frames.back());
			frames.back().expect_key = true;
			++frames.back().kept;
		}
	};
	// Copies one complete JSON value starting at json[i] verbatim without recursion.
	const auto copy_raw_value = [&] {
		const char first = json[i];
		if (first == '{' || first == '[') {
			const std::size_t start = i;
			std::size_t depth = 0;
			while (i < json.size()) {
				const char c = json[i];
				if (c == '"') {
					(void)string_token();
					continue;
				}
				if (c == '{' || c == '[') {
					++depth;
				} else if (c == '}' || c == ']') {
					--depth;
					if (depth == 0) {
						++i;
						break;
					}
				}
				++i;
			}
			out.append(json.substr(start, i - start));
			return;
		}
		if (first == '"') {
			out.append(string_token());
			return;
		}
		const std::size_t start = i;
		while (i < json.size() && json[i] != ',' && json[i] != '}' && json[i] != ']' &&
			   !is_json_space(json[i])) {
			++i;
		}
		out.append(json.substr(start, i - start));
	};

	while (i < json.size()) {
		skip_space();
		if (i >= json.size()) {
			break;
		}
		const char ch = json[i];
		if (!frames.empty() && frames.back().object && frames.back().expect_key && ch == '"') {
			const std::string_view key = string_token();
			skip_space();
			if (i < json.size() && json[i] == ':') {
				++i;
			}
			skip_space();
			if (json.substr(i, 4) == "null") {
				const std::size_t after = i + 4;
				std::size_t next = after;
				while (next < json.size() && is_json_space(json[next])) {
					++next;
				}
				if (next >= json.size() || json[next] == ',' || json[next] == '}') {
					i = after;
					continue;
				}
			}
			std::string_view decoded_key;
			const bool track_key = key_depth < max_preserve_depth;
			if (track_key) {
				decoded_key = decode_json_key(key, key_scratch);
				if (i < json.size() && json[i] != '}' && json[i] != ']' && json[i] != ',' &&
					matches_any_pattern(key_stack, decoded_key, preserve_paths)) {
					if (frames.back().kept > 0) {
						out.push_back(',');
					}
					out.append(key).push_back(':');
					copy_raw_value();
					++frames.back().kept;
					continue;
				}
			}
			if (frames.back().kept > 0) {
				out.push_back(',');
			}
			out.append(key).push_back(':');
			frames.back().expect_key = false;
			if (max_preserve_depth > 0 && i < json.size() && (json[i] == '{' || json[i] == '[')) {
				if (key_depth + 1 < max_preserve_depth) {
					key_stack.emplace_back(decoded_key);
					frames.back().pushed_to_stack = true;
				}
				++key_depth;
				frames.back().incremented_depth = true;
			}
			continue;
		}
		switch (ch) {
			case '{':
				out.push_back('{');
				frames.push_back({.object = true, .expect_key = true, .kept = 0});
				++i;
				break;
			case '[':
				out.push_back('[');
				frames.push_back({.object = false, .expect_key = false, .kept = 0});
				++i;
				break;
			case '}':
			case ']':
				out.push_back(ch);
				if (!frames.empty()) {
					pop_active_key(frames.back());
					frames.pop_back();
				}
				++i;
				value_done();
				break;
			case ',':
				// Objects re-emit their own commas so dropped members leave none behind.
				if (frames.empty() || !frames.back().object) {
					out.push_back(',');
				} else if (!frames.back().expect_key) {
					pop_active_key(frames.back());
					frames.back().expect_key = true;
				}
				++i;
				break;
			case '"':
				out.append(string_token());
				value_done();
				break;
			default: {
				const std::size_t start = i;
				while (i < json.size() && json[i] != ',' && json[i] != '}' && json[i] != ']' &&
					   !is_json_space(json[i])) {
					++i;
				}
				out.append(json.substr(start, i - start));
				value_done();
				break;
			}
		}
	}
	return out;
}

} // namespace kalshi::detail
