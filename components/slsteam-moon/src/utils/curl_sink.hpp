// SPDX-License-Identifier: AGPL-3.0-only
#pragma once

#include <curl/curl.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

// A libcurl body sink that keeps at most `limit` bytes. The write callback runs
// inside libcurl's C frames, so it never throws: past the limit, or when the
// string cannot grow, it returns 0 and libcurl ends the transfer with
// CURLE_WRITE_ERROR.
struct CurlBodySink
{
	std::string* out;
	std::size_t limit;
};

inline std::size_t curlBodySinkWrite(const char* data, std::size_t size,
                                     std::size_t count, CurlBodySink* sink) noexcept
{
	if (size && count > SIZE_MAX / size) return 0;
	const std::size_t bytes = size * count;
	if (sink->out->size() > sink->limit || bytes > sink->limit - sink->out->size())
		return 0;
	try
	{
		sink->out->append(data, bytes);
	}
	catch (...)
	{
		return 0;
	}
	return bytes;
}

// Only follow redirects once the protocol allowlist is set, so HTTPS requests
// cannot be redirected to plain HTTP.
inline void curlEnableSafeRedirects(CURL* handle, auto&& setopt, std::string_view url) noexcept
{
	const bool https = url.starts_with("https://");
	CURLcode result = CURLE_UNKNOWN_OPTION;
#if LIBCURL_VERSION_NUM >= 0x075500 // 7.85.0
	result = setopt(handle, CURLOPT_REDIR_PROTOCOLS_STR, https ? "https" : "http,https");
#endif
	// Steam can load a libcurl older than the headers used for this build.
	if (result == CURLE_UNKNOWN_OPTION)
	{
		const long mask = https ? CURLPROTO_HTTPS : (CURLPROTO_HTTP | CURLPROTO_HTTPS);
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
		result = setopt(handle, CURLOPT_REDIR_PROTOCOLS, mask);
#pragma GCC diagnostic pop
	}
	if (result == CURLE_OK)
		setopt(handle, CURLOPT_FOLLOWLOCATION, 1L);
}
