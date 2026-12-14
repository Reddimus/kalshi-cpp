// Replays the checked-in fuzz seed corpus and deterministic mutations through
// the same entry points as the opt-in libFuzzer targets.

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <iterator>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "fuzz_entries.hpp"

namespace {

class SplitMix64 {
public:
	explicit constexpr SplitMix64(std::uint64_t seed) noexcept : state_(seed) {}

	[[nodiscard]] constexpr std::uint64_t next() noexcept {
		std::uint64_t z = (state_ += 0x9E3779B97F4A7C15ULL);
		z = (z ^ (z >> 30U)) * 0xBF58476D1CE4E5B9ULL;
		z = (z ^ (z >> 27U)) * 0x94D049BB133111EBULL;
		return z ^ (z >> 31U);
	}

private:
	std::uint64_t state_;
};

std::vector<std::pair<std::string, std::string>> load_seeds(std::string_view suite) {
	const std::filesystem::path dir = std::filesystem::path{KALSHI_FUZZ_SEEDS_DIR} / suite;
	std::vector<std::filesystem::path> paths;
	for (const std::filesystem::directory_entry& entry : std::filesystem::directory_iterator(dir)) {
		if (entry.is_regular_file()) {
			paths.push_back(entry.path());
		}
	}
	std::sort(paths.begin(), paths.end());

	std::vector<std::pair<std::string, std::string>> seeds;
	seeds.reserve(paths.size());
	for (const std::filesystem::path& path : paths) {
		std::ifstream input(path, std::ios::binary);
		std::string bytes{std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
		seeds.emplace_back(path.filename().string(), std::move(bytes));
	}
	return seeds;
}

std::string mutate_seed(std::string_view base, std::string_view peer, SplitMix64& rng) {
	std::string mutated{base};
	const std::uint64_t op = rng.next() % 5U;
	if (op == 0U && !mutated.empty()) {
		// Flip one byte to a JSON delimiter, NUL, quote, backslash, or random byte.
		constexpr std::string_view kInteresting{"{}[]\":,\\\0ntf ", 13};
		const std::size_t pos = static_cast<std::size_t>(rng.next() % mutated.size());
		const std::uint64_t pick = rng.next();
		mutated[pos] =
			(pick & 1U) == 0U
				? kInteresting[static_cast<std::size_t>((pick >> 1U) % kInteresting.size())]
				: static_cast<char>(pick & 0xFFU);
	} else if (op == 1U && !mutated.empty()) {
		// Truncate at a random prefix.
		mutated.resize(static_cast<std::size_t>(rng.next() % mutated.size()));
	} else if (op == 2U && !mutated.empty()) {
		// Delete a short slice.
		const std::size_t pos = static_cast<std::size_t>(rng.next() % mutated.size());
		const std::size_t len = std::min<std::size_t>(
			mutated.size() - pos, 1U + static_cast<std::size_t>(rng.next() % 8U));
		mutated.erase(pos, len);
	} else if (op == 3U && !peer.empty()) {
		// Splice prefix of base with suffix of peer.
		const std::size_t cut_a =
			mutated.empty() ? 0U : static_cast<std::size_t>(rng.next() % (mutated.size() + 1U));
		const std::size_t cut_b = static_cast<std::size_t>(rng.next() % peer.size());
		mutated.resize(cut_a);
		mutated.append(peer.substr(cut_b));
	} else {
		// Insert a JSON token or NUL byte.
		constexpr std::array<std::string_view, 6> kTokens{
			"null", R"("\u0000")", R"({"a":null})", ",,", "[]", std::string_view{"\0", 1}};
		const std::size_t pos =
			mutated.empty() ? 0U : static_cast<std::size_t>(rng.next() % (mutated.size() + 1U));
		mutated.insert(pos, kTokens[static_cast<std::size_t>(rng.next() % kTokens.size())]);
	}
	return mutated;
}

template <typename Check>
void replay_suite(std::string_view suite, std::uint64_t seed_value, Check check) {
	const std::vector<std::pair<std::string, std::string>> seeds = load_seeds(suite);
	ASSERT_FALSE(seeds.empty()) << "missing seed corpus for " << suite;

	for (const auto& [name, bytes] : seeds) {
		const std::string error = check(bytes);
		EXPECT_TRUE(error.empty()) << suite << "/" << name << ": " << error;
	}

	SplitMix64 rng{seed_value};
	constexpr std::size_t kMutationsPerSeed = 32;
	for (std::size_t idx = 0; idx < seeds.size(); ++idx) {
		for (std::size_t round = 0; round < kMutationsPerSeed; ++round) {
			const std::string& peer =
				seeds[static_cast<std::size_t>(rng.next() % seeds.size())].second;
			const std::string mutated = mutate_seed(seeds[idx].second, peer, rng);
			const std::string error = check(mutated);
			EXPECT_TRUE(error.empty())
				<< suite << "/" << seeds[idx].first << " mutation #" << round << ": " << error;
		}
	}
}

} // namespace

TEST(FuzzCorpus, StripNullsSeedsAndMutationsPreserveInvariants) {
	replay_suite("strip_nulls", 0x4B414C534849534EULL, kalshi::fuzz::check_strip_nulls);
}

TEST(FuzzCorpus, RestDecodeSeedsAndMutationsFailClosed) {
	replay_suite("rest_decode", 0x4B414C5348495244ULL, kalshi::fuzz::check_rest_decode);
}

TEST(FuzzCorpus, WsFramesSeedsAndMutationsFailClosed) {
	replay_suite("ws_frames", 0x4B414C5348495753ULL, kalshi::fuzz::check_ws_frames);
}
