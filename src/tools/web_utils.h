#pragma once

#include <QByteArray>
#include <QList>
#include <QString>
#include <functional>

class QHostAddress;
class QNetworkReply;

namespace LlamaCpp::Tools {

//! The HTTP status code of the response (0 when the request failed before a
//! response arrived, e.g. a timeout or a DNS error).
using HttpResponseCallback = std::function<void(const QByteArray &body,
                                                const QString &contentType,
                                                int statusCode,
                                                const QString &error)>;

/*! Asynchronous HTTP GET with a transfer timeout and response-size cap; \a done
    is called exactly once (on failure \a error is a message; \a body carries
    the response body when one arrived - e.g. an HTTP 429 answer - and is
    empty otherwise). \a replyOut, if set, takes the in-flight QNetworkReply
    for aborting (deleted before \a done). */
void httpGet(const QString &url,
             int timeoutSeconds,
             qint64 maxResponseBytes,
             HttpResponseCallback done,
             QNetworkReply **replyOut = nullptr);

//! A current desktop Firefox user agent for the host platform; some endpoints
//! (e.g. the DuckDuckGo HTML search) require browser-like clients.
QString browserUserAgent();

/*! True when \a address is public and safe to fetch on behalf of the model:
    not loopback, link-local, private, reserved, or an IPv4 embedded in IPv6. */
bool isPublicAddress(const QHostAddress &address);

/*! Like httpGet, but for untrusted (model-supplied) URLs, against SSRF: only
    http(s) is allowed, and the host must resolve to public addresses before the
    request and on every redirect. Limit: a short-TTL DNS rebinding can race it. */
void httpGetPublic(const QString &url,
                   int timeoutSeconds,
                   qint64 maxResponseBytes,
                   HttpResponseCallback done,
                   QNetworkReply **replyOut = nullptr);

/*! Like httpGet, but also sends the given raw headers. */
void httpGet(const QString &url,
             const QList<QPair<QByteArray, QByteArray>> &headers,
             int timeoutSeconds,
             qint64 maxResponseBytes,
             HttpResponseCallback done,
             QNetworkReply **replyOut = nullptr);

/*! Like httpGet, but POSTs \a body with the given raw headers. */
void httpPost(const QString &url,
              const QByteArray &body,
              const QList<QPair<QByteArray, QByteArray>> &headers,
              int timeoutSeconds,
              qint64 maxResponseBytes,
              HttpResponseCallback done,
              QNetworkReply **replyOut = nullptr);

//! Decodes the HTML entities that occur in text content (&amp;, &lt;, &gt;,
//! &quot;, &#x27;/&#39;/&apos;, &nbsp;).
QString decodeHtmlEntities(const QString &s);

//! Removes all HTML tags from \a s, decodes the entities and collapses
//! whitespace runs to single spaces (the result is trimmed).
QString stripHtmlTags(const QString &s);

} // namespace LlamaCpp::Tools
