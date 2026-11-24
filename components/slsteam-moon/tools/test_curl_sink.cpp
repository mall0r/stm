// The provider, CM-directory and manifest-archive GETs share one bounded,
// non-throwing body sink and one redirect rule (make test-curl-sink).
#include "../src/utils/curl_sink.hpp"

#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>

static int g_failures = 0;
#define CHECK(cond, msg)                                               \
	do {                                                               \
		if (!(cond)) { std::printf("FAIL: %s\n", msg); ++g_failures; } \
		else         { std::printf("ok:   %s\n", msg); }               \
	} while (0)

struct RedirectOptions
{
	CURLcode stringResult = CURLE_UNKNOWN_OPTION;
	std::string_view protocols;
	long mask = 0;
	long follow = 0;

	CURLcode operator()(CURL*, CURLoption option, long value)
	{
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
		constexpr auto legacyProtocolOption = CURLOPT_REDIR_PROTOCOLS;
#pragma GCC diagnostic pop
		if (option == CURLOPT_FOLLOWLOCATION)
			follow = value;
		else if (option == legacyProtocolOption)
			mask = value;
		else
			return CURLE_UNKNOWN_OPTION;
		return CURLE_OK;
	}

#if LIBCURL_VERSION_NUM >= 0x075500
	CURLcode operator()(CURL*, CURLoption option, const char* value)
	{
		if (option != CURLOPT_REDIR_PROTOCOLS_STR) return CURLE_UNKNOWN_OPTION;
		protocols = value;
		return stringResult;
	}
#endif
};

int main()
{
	std::string body;
	CurlBodySink sink{&body, 10};
	CHECK(curlBodySinkWrite("abcdef", 1, 6, &sink) == 6 && body == "abcdef",
	      "a chunk under the limit is kept");
	CHECK(curlBodySinkWrite("ghijk", 1, 5, &sink) == 0 && body == "abcdef",
	      "a chunk that would pass the limit ends the transfer and is not kept");
	CHECK(curlBodySinkWrite("ghij", 1, 4, &sink) == 4 && body.size() == 10,
	      "the body may fill the limit exactly");
	CHECK(curlBodySinkWrite("x", SIZE_MAX, 2, &sink) == 0 && body.size() == 10,
	      "an overflowing size * count is refused");
	RedirectOptions options;
#if LIBCURL_VERSION_NUM >= 0x075500
	options.stringResult = CURLE_OK;
	curlEnableSafeRedirects(nullptr, options, "https://example.test/");
	CHECK(options.protocols == "https" && options.mask == 0 && options.follow == 1,
	      "the string option restricts HTTPS requests to HTTPS redirects");
	options = {};
	options.stringResult = CURLE_OK;
	curlEnableSafeRedirects(nullptr, options, "http://example.test/");
	CHECK(options.protocols == "http,https" && options.mask == 0 && options.follow == 1,
	      "the string option permits HTTP or HTTPS redirects for plain HTTP requests");
	options = {};
	options.stringResult = CURLE_BAD_FUNCTION_ARGUMENT;
	curlEnableSafeRedirects(nullptr, options, "https://example.test/");
	CHECK(options.mask == 0 && options.follow == 0,
	      "a protocol configuration error does not enable redirects");
#endif
	options = {};
	curlEnableSafeRedirects(nullptr, options, "https://example.test/");
	CHECK(options.mask == CURLPROTO_HTTPS && options.follow == 1,
	      "the legacy option restricts HTTPS requests to HTTPS redirects");
	options = {};
	curlEnableSafeRedirects(nullptr, options, "http://example.test/");
	CHECK(options.mask == (CURLPROTO_HTTP | CURLPROTO_HTTPS) && options.follow == 1,
	      "the legacy option permits HTTP or HTTPS redirects for plain HTTP requests");
	if (g_failures == 0) std::printf("\nall curl sink checks passed\n");
	return g_failures == 0 ? 0 : 1;
}
