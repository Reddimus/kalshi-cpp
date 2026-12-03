#pragma once

#include "kalshi/error.hpp"

#include <string>
#include <string_view>

namespace kalshi::detail {

struct WsEndpoint {
	/// A DNS name or an IP address. An IPv6 address has no brackets.
	std::string host;
	/// The Host header: `host`, in brackets when it is an IPv6 address, then
	/// `:port` unless the port is the scheme's default.
	std::string authority;
	std::string path;
	int port{0};
	bool use_ssl{false};
};

[[nodiscard]] Result<WsEndpoint> parse_ws_endpoint(std::string_view url);

} // namespace kalshi::detail
