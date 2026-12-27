#pragma once

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <map>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace kalshi::test {

#ifdef _WIN32
using Socket = SOCKET;
using PollDescriptor = WSAPOLLFD;
using AddressLength = int;
constexpr Socket kInvalidSocket = INVALID_SOCKET;
inline void close_socket(Socket socket) {
	(void)::closesocket(socket);
}
inline void initialize_sockets() {
	struct Winsock {
		Winsock() {
			WSADATA data{};
			if (::WSAStartup(MAKEWORD(2, 2), &data) != 0) {
				throw std::runtime_error("WSAStartup() failed");
			}
		}
		~Winsock() { (void)::WSACleanup(); }
	};
	static const Winsock initialized;
}
#else
using Socket = int;
using PollDescriptor = pollfd;
using AddressLength = socklen_t;
constexpr Socket kInvalidSocket = -1;
inline void close_socket(Socket socket) {
	(void)::close(socket);
}
inline void initialize_sockets() {}
#endif
using SocketIoResult = decltype(::recv(Socket{}, nullptr, 0, 0));

struct RecordedRequest {
	std::size_t connection_id{0}; // accept sequence, independent of socket descriptor reuse
	std::string method;
	std::string target;
	std::map<std::string, std::string> headers; // lower-case names
	std::string body;
};

/// Accepts connections on 127.0.0.1, records each request, and replies with a
/// fixed response, or never replies when `response` is empty.
class LoopbackServer {
public:
	explicit LoopbackServer(std::string response) : response_(std::move(response)) {
		initialize_sockets();
		listener_ = ::socket(AF_INET, SOCK_STREAM, 0);
		sockaddr_in address{};
		address.sin_family = AF_INET;
		address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		address.sin_port = 0;
		if (listener_ == kInvalidSocket ||
			::bind(listener_, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0 ||
			::listen(listener_, 8) != 0) {
			if (listener_ != kInvalidSocket) {
				close_socket(listener_);
				listener_ = kInvalidSocket;
			}
			return;
		}
		AddressLength length = sizeof(address);
		::getsockname(listener_, reinterpret_cast<sockaddr*>(&address), &length);
		port_ = ntohs(address.sin_port);
		thread_ = std::thread([this] { serve(); });
	}

	~LoopbackServer() {
		stopping_ = true;
		if (thread_.joinable()) {
			thread_.join();
		}
		if (listener_ != kInvalidSocket) {
			close_socket(listener_);
			listener_ = kInvalidSocket;
		}
	}

	LoopbackServer(const LoopbackServer&) = delete;
	LoopbackServer& operator=(const LoopbackServer&) = delete;

	[[nodiscard]] std::string base_url() const {
		return "http://127.0.0.1:" + std::to_string(port_) + "/trade-api/v2";
	}

	[[nodiscard]] std::uint16_t port() const { return port_; }

	[[nodiscard]] RecordedRequest last() const {
		const std::scoped_lock lock(mutex_);
		return requests_.empty() ? RecordedRequest{} : requests_.back();
	}

private:
	void serve() {
		Socket connection = kInvalidSocket;
		std::size_t connection_id = 0;
		while (!stopping_) {
			// These clients send one request at a time. While a keep-alive socket is
			// idle, the next request can arrive on it or on a new connection.
			PollDescriptor waiting[]{{listener_, POLLIN, 0}, {connection, POLLIN, 0}};
			const unsigned int count = connection == kInvalidSocket ? 1U : 2U;
			// poll(), not select(): FD_SET aborts on descriptors above FD_SETSIZE.
#ifdef _WIN32
			const int ready = ::WSAPoll(waiting, count, 20);
#else
			const int ready = ::poll(waiting, count, 20);
#endif
			if (ready <= 0) {
				continue;
			}
			if (waiting[0].revents & POLLIN) {
				const Socket next = ::accept(listener_, nullptr, nullptr);
				if (next == kInvalidSocket) {
					continue;
				}
				if (connection != kInvalidSocket) {
					close_socket(connection);
				}
				connection = next;
				++connection_id;
				continue;
			}
			if (waiting[1].revents != 0 && !handle(connection, connection_id)) {
				close_socket(connection);
				connection = kInvalidSocket;
			}
		}
		if (connection != kInvalidSocket) {
			close_socket(connection);
		}
	}

	// Return true to keep the socket available for another request.
	bool handle(Socket connection, std::size_t connection_id) {
		std::string data;
		std::array<char, 4096> buffer{};
		std::size_t header_end = std::string::npos;
		while ((header_end = data.find("\r\n\r\n")) == std::string::npos) {
			const SocketIoResult received =
				::recv(connection, buffer.data(), static_cast<int>(buffer.size()), 0);
			if (received <= 0) {
				return false;
			}
			data.append(buffer.data(), static_cast<std::size_t>(received));
		}

		RecordedRequest request;
		request.connection_id = connection_id;
		const std::string head = data.substr(0, header_end);
		const std::size_t line_end = head.find("\r\n");
		const std::string request_line =
			line_end == std::string::npos ? head : head.substr(0, line_end);
		const std::size_t space1 = request_line.find(' ');
		const std::size_t space2 = request_line.rfind(' ');
		if (space1 != std::string::npos && space2 != std::string::npos && space2 > space1) {
			request.method = request_line.substr(0, space1);
			const std::size_t target_start = space1 + 1;
			request.target = request_line.substr(target_start, space2 - target_start);
		}
		std::size_t position = line_end == std::string::npos ? head.size() : line_end + 2;
		while (position < head.size()) {
			const std::size_t crlf = head.find("\r\n", position);
			const std::size_t next = crlf == std::string::npos ? head.size() : crlf;
			const std::string line = head.substr(position, next - position);
			const std::size_t colon = line.find(':');
			if (colon != std::string::npos) {
				std::string name = line.substr(0, colon);
				std::transform(name.begin(), name.end(), name.begin(),
							   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
				const std::size_t value_start = line.find_first_not_of(' ', colon + 1);
				request.headers[name] =
					value_start == std::string::npos ? std::string{} : line.substr(value_start);
			}
			position = next + 2;
		}

		const std::size_t length = request.headers.contains("content-length")
									   ? std::stoul(request.headers["content-length"])
									   : 0;
		request.body = data.substr(header_end + 4);
		while (request.body.size() < length) {
			const SocketIoResult received =
				::recv(connection, buffer.data(), static_cast<int>(buffer.size()), 0);
			if (received <= 0) {
				break;
			}
			request.body.append(buffer.data(), static_cast<std::size_t>(received));
		}
		{
			const std::scoped_lock lock(mutex_);
			requests_.push_back(request);
		}

		if (response_.empty()) {
			while (!stopping_) {
				std::this_thread::sleep_for(std::chrono::milliseconds{10});
			}
			return false;
		}
#ifdef SO_NOSIGPIPE
		const int no_sigpipe = 1;
		(void)::setsockopt(connection, SOL_SOCKET, SO_NOSIGPIPE, &no_sigpipe, sizeof(no_sigpipe));
#endif
#ifdef MSG_NOSIGNAL
		constexpr int kSendFlags = MSG_NOSIGNAL;
#else
		constexpr int kSendFlags = 0;
#endif
		std::size_t sent = 0;
		while (sent < response_.size()) {
			const int chunk =
				static_cast<int>(std::min(response_.size() - sent, std::size_t{65536}));
			const SocketIoResult written =
				::send(connection, response_.data() + sent, chunk, kSendFlags);
			if (written <= 0) {
				return false;
			}
			sent += static_cast<std::size_t>(written);
		}
		return response_.find("\r\nConnection: keep-alive\r\n") != std::string::npos;
	}

	std::string response_;
	Socket listener_{kInvalidSocket};
	std::uint16_t port_{0};
	std::atomic<bool> stopping_{false};
	std::thread thread_;
	mutable std::mutex mutex_;
	std::vector<RecordedRequest> requests_;
};

inline std::string http_response(int status, std::string_view body, std::string_view extra = {}) {
	return "HTTP/1.1 " + std::to_string(status) +
		   " Status\r\nContent-Length: " + std::to_string(body.size()) +
		   "\r\nConnection: close\r\n" + std::string(extra) + "\r\n" + std::string(body);
}

} // namespace kalshi::test
