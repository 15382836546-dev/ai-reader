// =====================================================================
//  UrlUtils.cpp  —— 逐行中文注释版（附带模拟输入输出）
//  作用：把「OPDS 服务器地址」+「路径」拼成完整、可被 HTTP 客户端
//        接受的 URL，并对不安全字符做百分号(percent)编码。
//  位置：src/util/UrlUtils.cpp
// =====================================================================

#include "UrlUtils.h"

#include <cstdio>   // 提供 snprintf，用于把字节格式化成 "%XX" 形式

// ---------------------------------------------------------------------
//  外层命名空间：UrlUtils
//  （所有 URL 相关工具都放进这个命名空间，避免和其它模块的符号重名）
// ---------------------------------------------------------------------
namespace UrlUtils {

// =====================================================================
//  ★ 第二个命名空间：未命名命名空间（anonymous namespace）
//    写法：namespace { ... }  ← 名字故意留空
//    作用：
//      1. 它内部的符号（isHexDigit / shouldEncode）具有「内部链接
//         (internal linkage)」，等价于 C 语言的 static 函数。
//      2. 只在「当前这个 .cpp 文件」可见，别的 .cpp 即使声明了同名
//         函数也链接不到这里，因此从根本上杜绝了跨文件同名冲突。
//      3. 编译器/链接器知道它不会被外部引用，可以做更好的优化，
//         且不会导出到符号表。
//    一句话：把「仅本文件使用的私有辅助函数」藏起来，对外不可见。
// =====================================================================
namespace {

// ---------------------------------------------------------------------
// isHexDigit —— 判断单个字符是不是十六进制数字
//   输入  c : 一个 char
//   返回  bool: c 属于 '0'-'9' / 'A'-'F' / 'a'-'f' 则为 true
//   模拟:
//     isHexDigit('5') -> true
//     isHexDigit('A') -> true
//     isHexDigit('f') -> true
//     isHexDigit('G') -> false
//     isHexDigit('/') -> false
// ---------------------------------------------------------------------
bool isHexDigit(const char c) {
  return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'F') || (c >= 'a' && c <= 'f');
}

// ---------------------------------------------------------------------
// shouldEncode —— 判断一个字节是否需要百分号编码
//   输入  c : unsigned char（用无符号避免负数扩展导致比较出错）
//   返回  bool: 需要编码返回 true
//   规则: 控制字符/空格(<=0x20)、DEL及以上(>=0x7f)、以及一批
//         有特殊含义的 ASCII 字符都要编码。
//   模拟:
//     shouldEncode(' ')     // 0x20 -> true   （空格）
//     shouldEncode('\n')    // 0x0A -> true   （控制字符）
//     shouldEncode('"')     // -> true
//     shouldEncode('<')     // -> true
//     shouldEncode('>')     // -> true
//     shouldEncode('\\')    // -> true
//     shouldEncode('^')     // -> true
//     shouldEncode('`')     // -> true
//     shouldEncode('{')     // -> true
//     shouldEncode('|')     // -> true
//     shouldEncode('}')     // -> true
//     shouldEncode('a')     // -> false  （普通字母不编码）
//     shouldEncode('/')     // -> false  （斜杠是路径分隔符，保留）
//     shouldEncode(':')     // -> false
// ---------------------------------------------------------------------
bool shouldEncode(const unsigned char c) {
  if (c <= 0x20 || c >= 0x7f) return true;   // 控制字符、空格、DEL 及以上
  switch (c) {
    case '"':
    case '<':
    case '>':
    case '\\':
    case '^':
    case '`':
    case '{':
    case '|':
    case '}':
      return true;                            // 这些字符在 URL 里有特殊含义，必须编码
    default:
      return false;
  }
}
}  // namespace（未命名命名空间结束）


// =====================================================================
// ensureProtocol —— 给没有协议的地址补上 "http://"
//   输入  url : 可能是 "example.com" 或 "https://example.com/path"
//   返回  std::string: 含 "://" 原样返回；否则前面拼 "http://"
//   模拟:
//     ensureProtocol("example.com")              -> "http://example.com"
//     ensureProtocol("https://example.com/path") -> "https://example.com/path"
//     ensureProtocol("ftp://x.io")               -> "ftp://x.io"
// =====================================================================
std::string ensureProtocol(const std::string& url) {
  // 调用 std::string::find("://")：在 url 中查找协议分隔符
  //   找到 -> 返回位置下标(size_t)；找不到 -> 返回 std::string::npos
  // 模拟: "example.com".find("://") == npos  => 进入补协议分支
  if (url.find("://") == std::string::npos) {
    return "http://" + url;                       // 结果: "http://example.com"
  }
  return url;                                      // 已有协议，原样返回
}


// =====================================================================
// extractHost —— 从完整 URL 中抽出「协议+主机」部分
//   输入  url : 任意形式 URL
//   返回  std::string: 形如 "http://example.com"（到第一个 '/' 之前）
//   模拟:
//     extractHost("https://example.com/path/a") -> "https://example.com"
//     extractHost("example.com/path")            -> "example.com"
//     extractHost("http://example.com")          -> "http://example.com"
//     extractHost("http://example.com/")         -> "http://example.com"
// =====================================================================
std::string extractHost(const std::string& url) {
  // 调用 find("://") 定位协议结尾
  //   模拟: "https://example.com/path" 中 "://" 在下标 6
  const size_t protocolEnd = url.find("://");

  if (protocolEnd == std::string::npos) {
    // 没有协议：找第一个 '/' 作为路径起点
    const size_t firstSlash = url.find('/');      // 模拟 "example.com/path" -> 11
    // 没有 '/' 说明整串就是主机；否则取 '/' 之前的部分
    return firstSlash == std::string::npos ? url : url.substr(0, firstSlash);
          // 模拟: "example.com/path".substr(0,11) -> "example.com"
  }

  // 有协议：主机从 "://" 之后第 3 个字符开始
  const size_t hostStart = protocolEnd + 3;       // 模拟: 6 + 3 = 9
  // 从 hostStart 起找第一个 '/'（路径开始）
  const size_t pathStart = url.find('/', hostStart);
                                                  // 模拟: 在 "https://example.com/path" 中 -> 20
  // 没找到 '/' 说明 URL 只有主机；否则取 '/' 之前
  return pathStart == std::string::npos ? url : url.substr(0, pathStart);
          // 模拟: substr(0,20) -> "https://example.com"
}


// =====================================================================
// encodeUnsafeUrlChars —— 对 URL 中不安全的字符做百分号编码
//   输入  url : 原始字符串（可能含空格、<>、未编码的 % 等）
//   返回  std::string: 编码后的字符串，例如空格变 %20
//   编码规则:
//     - 已经是合法 "%XX" 形式的，原样保留（不二次编码）
//     - 单个 '%' 或其它需编码字符 -> 用 snprintf 写成 "%%%02X"
//     - 安全字符 -> 原样保留
//   模拟:
//     encodeUnsafeUrlChars("a b")           -> "a%20b"
//     encodeUnsafeUrlChars("a<b>")          -> "a%3Cb%3E"
//     encodeUnsafeUrlChars("file%20name")   -> "file%20name"  (已是 %20，保留)
//     encodeUnsafeUrlChars("a~z")           -> "a~z"          (~ 不在黑名单，保留)
// =====================================================================
std::string encodeUnsafeUrlChars(const std::string& url) {
  std::string out;
  out.reserve(url.size());                         // 预分配，避免多次扩容

  for (size_t i = 0; i < url.size(); ++i) {
    const unsigned char c = static_cast<unsigned char>(url[i]);

    // 情形1：遇到 '%' 且后面两位是合法十六进制 -> 已是编码，整体原样保留
    //   调用 isHexDigit() 判断第 i+1、i+2 位是否都是 hex
    //   模拟: "file%20name" 在 i=4 处 c=='%', url[5]='2',url[6]='0' 都是 hex
    //         -> 把 "%20" 三段依次追加，i 再 +2 跳过这两位
    if (c == '%' && i + 2 < url.size() && isHexDigit(url[i + 1]) && isHexDigit(url[i + 2])) {
      out += url[i];                               // 追加 '%'
      out += url[i + 1];                           // 追加 '2'
      out += url[i + 2];                           // 追加 '0'
      i += 2;                                      // 跳过已处理的两位
    }
    // 情形2：单独的 '%'（后两位不是 hex）或属于 shouldEncode 黑名单 -> 编码
    //   调用 shouldEncode() 判断该字节是否需要编码
    //   模拟: "a b" 在 i=1 处 c==' '(0x20)，shouldEncode(' ')=true
    //         -> snprintf(encoded,"%%%02X",0x20) 得到 "%20"
    else if (c == '%' || shouldEncode(c)) {
      char encoded[4];                             // 存 "%XX\0"，最多 4 字节
      snprintf(encoded, sizeof(encoded), "%%%02X", c);   // %02X 大写两位十六进制
      out += encoded;                              // 追加如 "%20"
    }
    // 情形3：安全字符 -> 原样保留
    else {
      out += static_cast<char>(c);
    }
  }
  return out;                                      // 返回编码后完整字符串
}


// =====================================================================
// encodeQueryParam —— 对「查询参数值」做严格的百分号编码（RFC 3986）
//   输入  value : 要放进 "?key=value" 中 value 部分的原始字符串
//   返回  std::string: 编码后字符串
//   规则: 仅保留 unreserved 字符(字母/数字/'-' / '.' / '_' / '~')，
//         其余一律编码为 %XX（大写两位十六进制）。
//   与 encodeUnsafeUrlChars 的区别:
//     - 后者保留 '&' '=' '#' '?' 等，只能用于整条 URL 的路径/主机部分；
//     - 本函数编码一切非 unreserved 字符，适合直接做 query 参数的 value，
//       可正确转义 ' " 空格 & = # ? 等会破坏 query 解析的字符。
//   模拟:
//     encodeQueryParam("/cloud/97/Hegel's Lectures.txt")
//         -> "/cloud/97/Hegel%27s%20Lectures.txt"
//     encodeQueryParam("a&b=c")  -> "a%26b%3Dc"
//     encodeQueryParam("a b.txt")-> "a%20b.txt"
// =====================================================================
std::string encodeQueryParam(const std::string& value) {
  std::string out;
  out.reserve(value.size() + value.size() / 3);   // 预分配，最坏约扩张 3 倍
  for (unsigned char c : value) {
    // unreserved 字符原样保留；其余编码为 %XX
    if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
        (c >= '0' && c <= '9') || c == '-' || c == '.' || c == '_' || c == '~') {
      out += static_cast<char>(c);
    } else {
      char enc[4];                                 // 存 "%XX\0"，最多 4 字节
      snprintf(enc, sizeof(enc), "%%%02X", c);     // %02X 大写两位十六进制
      out += enc;                                  // 追加如 "%20" / "%27"
    }
  }
  return out;
}


// =====================================================================
// buildUrl —— 核心函数：由「服务器地址 + 路径」拼出最终完整 URL
//   输入  serverUrl : OPDS 服务器地址，如 "https://example.com/feed"
//         path      : 相对或绝对路径 / 完整 URL，如 "book1.epub" 或 "/cat.xml"
//   返回  std::string: 编码后的完整 URL
//
//   分支逻辑（按顺序）:
//     1) path 自带协议(含 "://") -> 它本身就是完整 URL，直接编码返回
//     2) path 为空 -> 返回编码后的 serverUrl
//     3) path 以 '/' 开头 -> 视为「主机根下的绝对路径」，只取主机 + path
//     4) 否则 -> 视为相对 serverUrl 的路径，拼到 serverUrl 后面
//        （先剥掉 serverUrl 上的 query 串 ?xxx，再补 '/' 连接）
//
//   模拟（来自真实调用点 OpdsBookBrowserActivity.cpp）:
//     a) buildUrl("https://example.com/feed/", "book1.epub")
//           -> path 非空、非绝对、base 末尾是 '/' -> "https://example.com/feed/book1.epub"
//     b) buildUrl("https://example.com/feed",  "book1.epub")
//           -> base 末尾是 'd' -> "https://example.com/feed/book1.epub"
//     c) buildUrl("https://example.com",        "/catalog.xml")
//           -> path 以 '/' 开头 -> extractHost 取 "https://example.com"
//           -> "https://example.com/catalog.xml"
//     d) buildUrl("https://example.com/feed?x=1","book.epub")
//           -> 先剥掉 "?x=1" 得 "https://example.com/feed"
//           -> "https://example.com/feed/book.epub"
//     e) buildUrl("https://lib.org/catalog", "https://other.org/x.epub")
//           -> path 含 "://" -> 直接编码返回 "https://other.org/x.epub"
//     f) buildUrl("https://example.com",        "")
//           -> path 空 -> 编码后返回 "https://example.com"
// =====================================================================
std::string buildUrl(const std::string& serverUrl, const std::string& path) {
  // 分支1：path 已是完整 URL（含协议） -> 直接编码返回，不再拼接
  //   调用 std::string::find("://") 检测协议
  if (path.find("://") != std::string::npos) {
    // 调用 encodeUnsafeUrlChars(path) 编码后返回
    return encodeUnsafeUrlChars(path);            // 模拟 e): "https://other.org/x.epub"
  }

  // 调用 ensureProtocol(serverUrl)：保证 serverUrl 带协议
  //   模拟: ensureProtocol("https://example.com/feed") -> "https://example.com/feed"
  const std::string urlWithProtocol = ensureProtocol(serverUrl);

  // 分支2：path 为空 -> 直接返回编码后的 serverUrl
  if (path.empty()) {
    return encodeUnsafeUrlChars(urlWithProtocol); // 模拟 f): "https://example.com"
  }

  // 分支3：path 以 '/' 开头 -> 绝对路径（相对主机根）
  if (path[0] == '/') {
    // 调用 extractHost(urlWithProtocol)：抽出 "协议+主机"
    //   模拟 c): extractHost("https://example.com") -> "https://example.com"
    // 再调用 encodeUnsafeUrlChars("https://example.com" + "/catalog.xml")
    return encodeUnsafeUrlChars(extractHost(urlWithProtocol) + path);
          // 模拟 c): "https://example.com/catalog.xml"
  }

  // 分支4：相对路径 -> 拼到 serverUrl 后面
  std::string base = urlWithProtocol;             // 先复制一份基准
  // 调用 find('?')：查找 query 串起点，若 serverUrl 带 ?x=1 要先剥掉
  const size_t queryPos = base.find('?');         // 模拟 d): 找到 '?' 位置
  if (queryPos != std::string::npos) {
    base.resize(queryPos);                        // 模拟 d): "https://example.com/feed?x=1" -> ".../feed"
  }
  // base 末尾已是 '/' -> 直接拼
  if (base.back() == '/') {
    // 模拟 a): base="https://example.com/feed/" + "book1.epub"
    return encodeUnsafeUrlChars(base + path);     // -> "https://example.com/feed/book1.epub"
  }
  // base 末尾不是 '/' -> 中间补一个 '/' 再拼
  // 模拟 b): base="https://example.com/feed" + "/" + "book1.epub"
  return encodeUnsafeUrlChars(base + "/" + path); // -> "https://example.com/feed/book1.epub"
}

}  // namespace UrlUtils
