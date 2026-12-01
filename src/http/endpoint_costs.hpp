#pragma once

// Routing facts generated from spec/openapi.yaml into endpoint_costs.cpp.

#include "kalshi/http_client.hpp"

#include <string_view>

namespace kalshi::detail {

/// Whether `route`, a path without its `/trade-api/v2/` prefix, is an
/// operation's fixed path that another operation's path parameter also
/// matches, as `portfolio/orders/queue_positions` and
/// `portfolio/orders/{order_id}` do. Kalshi routes it to its own operation, so
/// only a cost rule without parameters can name it.
[[nodiscard]] bool is_shadowed_fixed_route(HttpMethod method, std::string_view route) noexcept;

} // namespace kalshi::detail
