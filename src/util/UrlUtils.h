#pragma once
#include <string>

namespace UrlUtils {

/**
 * Prepend http:// if no protocol specified (server will redirect to https if needed)
 */
std::string ensureProtocol(const std::string& url);

/**
 * Extract host with protocol from URL (e.g., "http://example.com" from "http://example.com/path")
 */
std::string extractHost(const std::string& url);

/**
 * Percent-encode raw characters that esp_http_client rejects in a URL.
 */
std::string encodeUnsafeUrlChars(const std::string& url);

/**
 * Percent-encode a QUERY PARAMETER VALUE using the strict RFC 3986 rule:
 * only unreserved characters (ALPHA / DIGIT / "-" / "." / "_" / "~") are kept,
 * everything else — space, single quote, double quote, '&', '=', '#', '?', etc.
 * — is encoded as %XX. Use this for the value placed after "key=" in a query
 * string, so unsafe symbols in file names (e.g. "Hegel's Lectures.txt") cannot
 * truncate the request or be misparsed by the server.
 */
std::string encodeQueryParam(const std::string& value);

/**
 * Build full URL from server URL and path.
 * If path starts with /, it's an absolute path from the host root.
 * Otherwise, it's relative to the server URL.
 */
std::string buildUrl(const std::string& serverUrl, const std::string& path);

}  // namespace UrlUtils
