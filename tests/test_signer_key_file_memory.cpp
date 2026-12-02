// Signer::from_pem_file and memory: key bytes must be wiped before the memory
// that held them is freed, and running out of memory must not throw.

#include "kalshi/signer.hpp"

#include <cstddef>
#include <cstdint>
#include <gtest/gtest.h>
#include <optional>
#include <string>
#include <string_view>

#include "support/allocation_counter.hpp"
#include "support/scratch_directory.hpp"
#include "test_signer_fixture.hpp"

namespace {

// Constant-initialized, so the observer can read them from operator delete.
constinit thread_local std::string_view key_text;
constinit thread_local std::uint64_t blocks_freed_with_key_text = 0;

void find_key_text(const void* block, std::size_t size) noexcept {
	const std::string_view contents{static_cast<const char*>(block), size};
	if (contents.find(key_text) != std::string_view::npos) {
		++blocks_freed_with_key_text;
	}
}

struct FreeObserverGuard {
	explicit FreeObserverGuard(kalshi::test::FreeObserver observer) {
		kalshi::test::set_free_observer(observer);
	}
	~FreeObserverGuard() { kalshi::test::set_free_observer(nullptr); }
	FreeObserverGuard(const FreeObserverGuard&) = delete;
	FreeObserverGuard& operator=(const FreeObserverGuard&) = delete;
};

TEST(SignerKeyFileMemory, FreedMemoryHoldsNoKeyBytes) {
	const kalshi::test::ScratchDirectory scratch;
	const std::string& pem = kalshi::test::private_key_pem();
	const std::string path = scratch.write("kalshi.pem", pem);
	// A stretch of the base64 body, from the middle of the key.
	key_text = std::string_view{pem}.substr(pem.size() / 2, 48);
	blocks_freed_with_key_text = 0;

	// The observer sees only blocks this thread frees through operator delete:
	// the SDK's read buffer and the path string, or a std::string or C++ stream
	// buffer if the read ever went through one. It does not see free(), so it
	// would miss a C stdio buffer or OpenSSL's own buffers. from_pem_file()
	// reads with read(2), or _read() on Windows, so it has no stdio buffer.
	bool loaded = false;
	{
		const FreeObserverGuard guard(find_key_text);
		loaded = kalshi::Signer::from_pem_file("key", path).has_value();
	}

	EXPECT_TRUE(loaded);
	EXPECT_EQ(blocks_freed_with_key_text, 0U);
}

TEST(SignerKeyFileMemory, RejectedFilesAreWipedToo) {
	const kalshi::test::ScratchDirectory scratch;
	// Readable, but not a key the SDK accepts.
	const std::string pem = kalshi::test::generate_pem("EC");
	const std::string path = scratch.write("ec.pem", pem);
	key_text = std::string_view{pem}.substr(pem.size() / 2, 48);
	blocks_freed_with_key_text = 0;

	bool loaded = false;
	{
		const FreeObserverGuard guard(find_key_text);
		loaded = kalshi::Signer::from_pem_file("key", path).has_value();
	}

	EXPECT_FALSE(loaded);
	EXPECT_EQ(blocks_freed_with_key_text, 0U);
}

TEST(SignerKeyFileMemory, RunningOutOfMemoryIsAnErrorNotAnException) {
	// Where every std::string allocates, even the last-resort Error does, so
	// from_pem_file() can throw std::bad_alloc once memory runs out.
#if defined(_ITERATOR_DEBUG_LEVEL) && _ITERATOR_DEBUG_LEVEL != 0
	GTEST_SKIP() << "MSVC debug iterators allocate for every string, so no Error can be built";
#elif defined(_GLIBCXX_USE_CXX11_ABI) && _GLIBCXX_USE_CXX11_ABI == 0
	GTEST_SKIP() << "copy-on-write strings allocate for any text, so no Error can be built";
#endif
	const kalshi::test::ScratchDirectory scratch;
	const std::string path = scratch.write("kalshi.pem", kalshi::test::private_key_pem());
	bool threw = false;
	std::optional<kalshi::ErrorCode> code;
	const std::uint64_t failures_before = kalshi::test::allocation_failures();

	kalshi::test::set_allocation_failure(true);
	try {
		const kalshi::Result<kalshi::Signer> signer = kalshi::Signer::from_pem_file("key", path);
		if (!signer) {
			code = signer.error().code;
		}
	} catch (...) {
		threw = true;
	}
	kalshi::test::set_allocation_failure(false);

	EXPECT_FALSE(threw);
	EXPECT_EQ(code, kalshi::ErrorCode::InvalidKey);
	EXPECT_GT(kalshi::test::allocation_failures(), failures_before);

	for (const std::string_view invalid_path : {std::string_view{}, std::string_view{"a\0b", 3}}) {
		bool invalid_threw = false;
		std::optional<kalshi::ErrorCode> invalid_code;
		const std::uint64_t invalid_failures_before = kalshi::test::allocation_failures();
		kalshi::test::set_allocation_failure(true);
		try {
			const kalshi::Result<kalshi::Signer> signer =
				kalshi::Signer::from_pem_file("key", invalid_path);
			if (!signer) {
				invalid_code = signer.error().code;
			}
		} catch (...) {
			invalid_threw = true;
		}
		kalshi::test::set_allocation_failure(false);
		EXPECT_FALSE(invalid_threw);
		EXPECT_EQ(invalid_code, kalshi::ErrorCode::InvalidKey);
		EXPECT_GT(kalshi::test::allocation_failures(), invalid_failures_before);
	}
}

} // namespace
