#include "ws_endpoint.hpp"

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <string>

namespace kalshi::detail {

namespace {

/// A DNS name or IPv4 address: labels of letters, digits, `-`, and `_` joined by
/// dots, with an optional trailing dot. `_` is not valid in a host name, but
/// resolvers accept it and container service names use it.
constexpr bool is_host_name(std::string_view host) {
	if (host.ends_with('.')) {
		host.remove_suffix(1);
	}
	if (host.size() > 253 ||
		host.find_first_not_of(
			"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_.") !=
			std::string_view::npos) {
		return false;
	}
	while (true) {
		const std::size_t dot = host.find('.');
		const std::string_view label = host.substr(0, dot);
		if (label.empty() || label.size() > 63) {
			return false;
		}
		if (dot == std::string_view::npos) {
			return true;
		}
		host.remove_prefix(dot + 1);
	}
}

/// The text between the brackets of an IPv6 address: hex digits, colons, and
/// the dots of an embedded IPv4 address. Two colons rule out a name or IPv4
/// address; the resolver checks the rest. Zone IDs (`%eth0`) are not supported.
constexpr bool is_ipv6_address(std::string_view host) {
	return host.size() <= 45 &&
		   host.find_first_not_of("0123456789abcdefABCDEF:.") == std::string_view::npos &&
		   std::ranges::count(host, ':') >= 2;
}

} // namespace

Result<WsEndpoint> parse_ws_endpoint(std::string_view url) {
	for (const unsigned char character : url) {
		if (character <= 0x20 || character == 0x7f) {
			return std::unexpected(Error{ErrorCode::InvalidRequest,
										 "WebSocket URL contains whitespace or control bytes"});
		}
	}

	bool use_ssl = false;
	std::string_view remainder;
	if (url.size() >= 6 && (url[0] == 'w' || url[0] == 'W') && (url[1] == 's' || url[1] == 'S') &&
		(url[2] == 's' || url[2] == 'S') && url.substr(3, 3) == "://") {
		use_ssl = true;
		remainder = url.substr(6);
	} else if (url.size() >= 5 && (url[0] == 'w' || url[0] == 'W') &&
			   (url[1] == 's' || url[1] == 'S') && url.substr(2, 3) == "://") {
		remainder = url.substr(5);
	} else {
		return std::unexpected(
			Error{ErrorCode::InvalidRequest, "WebSocket URL must use ws:// or wss://"});
	}

	const std::size_t path_pos = remainder.find_first_of("/?#");
	const std::string_view authority = remainder.substr(0, path_pos);
	if (authority.empty() || authority.find('@') != std::string_view::npos) {
		return std::unexpected(
			Error{ErrorCode::InvalidRequest, "WebSocket URL must contain a host"});
	}
	if (path_pos != std::string_view::npos && remainder[path_pos] == '#') {
		return std::unexpected(
			Error{ErrorCode::InvalidRequest, "WebSocket URL fragments are not supported"});
	}

	std::string_view host;
	std::string_view port_text;
	if (authority.front() == '[') {
		const std::size_t closing_bracket = authority.find(']');
		if (closing_bracket == std::string_view::npos || closing_bracket == 1) {
			return std::unexpected(
				Error{ErrorCode::InvalidRequest, "WebSocket URL contains an invalid IPv6 host"});
		}
		host = authority.substr(1, closing_bracket - 1);
		const std::string_view suffix = authority.substr(closing_bracket + 1);
		if (!suffix.empty()) {
			if (!suffix.starts_with(':')) {
				return std::unexpected(
					Error{ErrorCode::InvalidRequest, "WebSocket URL contains an invalid host"});
			}
			port_text = suffix.substr(1);
		}
	} else {
		const std::size_t colon = authority.rfind(':');
		if (colon == std::string_view::npos) {
			host = authority;
		} else {
			if (authority.find(':') != colon) {
				return std::unexpected(
					Error{ErrorCode::InvalidRequest, "IPv6 WebSocket hosts must use brackets"});
			}
			host = authority.substr(0, colon);
			port_text = authority.substr(colon + 1);
		}
	}

	if (host.empty()) {
		return std::unexpected(
			Error{ErrorCode::InvalidRequest, "WebSocket URL must contain a host"});
	}
	// The host goes to libwebsockets as an address, where other text can mean
	// something else: a leading `+` is a UNIX socket path.
	if (authority.front() == '[') {
		if (!is_ipv6_address(host)) {
			return std::unexpected(
				Error{ErrorCode::InvalidRequest, "WebSocket URL contains an invalid IPv6 host"});
		}
		// libwebsockets before 5.1 cuts the name it checks the certificate
		// against at the first colon. That leaves no name for an IPv6 address,
		// and the TLS library then accepts a trusted certificate for any host.
		if (use_ssl) {
			return std::unexpected(
				Error{ErrorCode::InvalidRequest,
					  "wss:// URLs cannot use an IPv6 address; use a DNS name or an IPv4 address"});
		}
	} else if (!is_host_name(host)) {
		return std::unexpected(Error{
			ErrorCode::InvalidRequest,
			"WebSocket URL host must be a DNS name, an IPv4 address, or a bracketed IPv6 address"});
	}

	int port = use_ssl ? 443 : 80;
	if (!port_text.empty()) {
		unsigned int parsed_port = 0;
		const auto [end, error] =
			std::from_chars(port_text.data(), port_text.data() + port_text.size(), parsed_port);
		if (error != std::errc{} || end != port_text.data() + port_text.size() ||
			parsed_port == 0 || parsed_port > 65535) {
			return std::unexpected(
				Error{ErrorCode::InvalidRequest, "WebSocket URL contains an invalid port"});
		}
		port = static_cast<int>(parsed_port);
	} else if (authority.ends_with(':')) {
		return std::unexpected(
			Error{ErrorCode::InvalidRequest, "WebSocket URL contains an invalid port"});
	}

	std::string path{"/"};
	if (path_pos != std::string_view::npos) {
		const std::string_view suffix = remainder.substr(path_pos);
		path =
			suffix.starts_with('?') ? std::string{"/"} + std::string{suffix} : std::string{suffix};
		if (path.find('#') != std::string::npos) {
			return std::unexpected(
				Error{ErrorCode::InvalidRequest, "WebSocket URL fragments are not supported"});
		}
	}

	const bool ipv6 = authority.front() == '[';
	std::string host_header = ipv6 ? "[" + std::string{host} + "]" : std::string{host};
	if (port != (use_ssl ? 443 : 80)) {
		host_header += ":" + std::to_string(port);
	}
	return WsEndpoint{std::string{host}, std::move(host_header), std::move(path), port, use_ssl};
}

} // namespace kalshi::detail
