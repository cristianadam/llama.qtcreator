#pragma once
#include "tool.h"

#include <QByteArray>
#include <QJsonObject>
#include <QList>
#include <QPair>
#include <QVector>

class QNetworkReply;
class QTimer;

namespace LlamaCpp::Tools {

class WebSearchTool : public Tool
{
public:
    ~WebSearchTool() override; // deletes a pending retry timer (see below)

    QString name() const override;
    QString streamingSummary(const QString &partialArguments) const override;
    QString toolDefinition() const override;
    QString oneLineSummary(const QJsonObject &args) const override;
    void run(const QJsonObject &arguments,
             std::function<void(const QString &output, bool ok)> done) const override;
    void abort() override;

private:
    //! The in-flight reply (nullptr when idle), so abort() can cancel the
    //! request.  Deleted by web_utils before the done callback runs.
    mutable QNetworkReply *m_reply = nullptr;
    //! A pending SearXNG 429 retry timer (nullptr when none), with the done
    //! callback it still owes - abort() cancels the timer and reports through
    //! it, so a retry can never outlive the tool or leave the caller hanging.
    //! Parentless (the method that arms it is const); deleted here, so it can
    //! never fire after the tool is gone.
    mutable QTimer *m_retryTimer = nullptr;
    mutable std::function<void(const QString &, bool)> m_retryDone;
    //! Set by abort(), so a reply that was already in flight when the tool was
    //! cancelled reports "canceled" instead of the transport error.
    mutable bool m_aborted = false;

    //! One SearXNG attempt; on HTTP 429 it re-runs after a delay (up to
    //! kSearxngMaxRetries times).  The tool stays alive until \a done fires
    //! (the caller holds the last shared_ptr until then), so the recursion
    //! needs no shared state of its own.
    void performSearxngAttempt(const QString &url,
                               const QList<QPair<QByteArray, QByteArray>> &headers,
                               int attempt,
                               int maxResults,
                               const QString &query,
                               const std::function<void(const QString &, bool)> &done) const;
};

struct SearchResult
{
    QString title;
    QString url;
    QString snippet;
};

//! Backend selection for the websearch tool.
struct WebSearchConfig
{
    //! One of "duckduckgo" (default, no API key), "exa", "google", "brave",
    //! "tavily" or "searxng".
    QString provider;
    QString exaUrl;
    QString exaApiKey;
    QString googleUrl;
    QString googleApiKey;
    QString googleCx;
    QString braveUrl;
    QString braveApiKey;
    QString tavilyUrl;
    QString tavilyApiKey;
    //! Base URL of the SearXNG instance (the "/search" path is appended).
    QString searxngUrl;

    static WebSearchConfig fromSettings();

    //! True when the selected backend has the credentials/endpoint needed to
    //! actually run a query (the tool is only advertised to the model then).
    bool isConfigured() const;
};

//! Extracts the LLM-friendly text from an MCP (JSON-RPC) tools/call response; handles both plain JSON and
//! server-sent-events bodies (the first "data: " line carrying a "text" content item). Returns an empty
//! string when no text content could be extracted.
QString parseMcpSearchResponse(const QString &body);

//! Parses the JSON of a Google Custom Search (customsearch/v1) response.
QVector<SearchResult> parseGoogleResults(const QJsonObject &response);

//! Parses the JSON of a Brave Search API (web/search) response.
QVector<SearchResult> parseBraveResults(const QJsonObject &response);

//! Parses the JSON of a Tavily (search) response.
QVector<SearchResult> parseTavilyResults(const QJsonObject &response);

//! Parses the JSON of a SearXNG (search?format=json) response.
QVector<SearchResult> parseSearxngResults(const QJsonObject &response);

//! Appends the SearXNG "/search" path to the instance's base URL (a URL
//! that already points at the search endpoint, with or without a trailing
//! slash, is returned unchanged).
QString searxngSearchUrl(const QString &baseUrl);

//! Parses the HTML of a DuckDuckGo (html.duckduckgo.com) results page.
QVector<SearchResult> parseDuckDuckGoResults(const QString &html);

//! Unwraps a DuckDuckGo redirector link ("//duckduckgo.com/l/?uddg=...") to
//! the target URL; a link without a "uddg" item is returned as-is
//! (resolved to an absolute URL when protocol-relative).
QString duckDuckGoResultUrl(const QString &href);

//! Appends the (optional) API key query parameter to an Exa MCP endpoint.
QString exaEndpointUrl(const QString &baseUrl, const QString &apiKey);

//! Formats the results in the numbered "title / url / snippet" layout.
QString formatResults(const QString &query, const QVector<SearchResult> &results);

} // namespace LlamaCpp::Tools
