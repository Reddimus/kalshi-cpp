// Shared setup for the examples: environment selection and API keys.
#pragma once

#include <cstdlib>
#include <iostream>
#include <kalshi/kalshi.hpp>
#include <optional>
#include <string>
#include <string_view>

namespace example {

/// KALSHI_ENV=demo selects the demo exchange; anything else is production.
inline kalshi::Environment environment() {
	const char* env = std::getenv("KALSHI_ENV");
	return env != nullptr && std::string_view{env} == "demo" ? kalshi::Environment::Demo
															 : kalshi::Environment::Production;
}

/// Loads KALSHI_API_KEY_ID and the PEM file named by KALSHI_API_KEY_FILE.
inline std::optional<kalshi::Signer> signer() {
	const char* raw_id = std::getenv("KALSHI_API_KEY_ID");
	const std::string key_id = raw_id != nullptr ? raw_id : "";
	const char* raw_file = std::getenv("KALSHI_API_KEY_FILE");
	const std::string key_file = raw_file != nullptr ? raw_file : "";
	if (key_id.empty() || key_file.empty()) {
		std::cerr << "Set KALSHI_API_KEY_ID and KALSHI_API_KEY_FILE for "
				  << (environment() == kalshi::Environment::Demo ? "https://demo.kalshi.co/"
																 : "https://kalshi.com/")
				  << " (Account > API keys). Demo and production keys are separate.\n";
		return std::nullopt;
	}
	kalshi::Result<kalshi::Signer> loaded = kalshi::Signer::from_pem_file(key_id, key_file);
	if (!loaded) {
		std::cerr << loaded.error().message << '\n';
		return std::nullopt;
	}
	return std::move(*loaded);
}

inline int fail(const kalshi::Error& error) {
	std::cerr << error.message << '\n';
	return 1;
}

} // namespace example
