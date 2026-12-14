#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>

#include "fuzz_entries.hpp"

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
	const std::string error = kalshi::fuzz::check_strip_nulls(
		std::string_view{reinterpret_cast<const char*>(data), size});
	if (!error.empty()) {
		std::fprintf(stderr, "%s\n", error.c_str());
		std::abort();
	}
	return 0;
}
