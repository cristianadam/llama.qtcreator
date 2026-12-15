#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QDateTime>
#include <QHostAddress>
#include <QImage>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPixmap>
#include <QEventLoop>
#include <QHostAddress>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QTextStream>
#include <QTimer>
#include <QTcpServer>
#include <QTcpSocket>
#include <QProcess>
#include <QProcessEnvironment>
#include <QRegularExpression>
#include <QSet>
#include <QSqlDatabase>
#include <QSqlQuery>
#include <QSysInfo>
#include <QTimeZone>
#include <QtTest/QtTest>

#include <tuple>

#include <coreplugin/documentmanager.h>
#include <projectexplorer/projectmanager.h>

#include <utils/filepath.h>

#include <llamachatmanager.h>
#include <llamahtmlexporter.h>
#include <llamasettings.h>
#include <llamathinkingsectionparser.h>
#include <llamastorage.h>
#include <memindex.h>
#include <projectinstructions.h>
#include <skills.h>
#include <markdownrenderer.h>
#include <modellogos.h>
#include <tools/apply_patch_tool.h>
#include <tools/factory.h>
#include <tools/linux_sandbox.h>
#include <tools/mcptool.h>
#include <tools/mcpclient.h>
#include <tools/macos_sandbox.h>
#include <tools/windows_sandbox.h>
#include <tools/mcpserverconfig.h>
#include <tools/patch.h>
#include <tools/bash_tool.h>
#include <tools/readfile_tool.h>
#include <tools/skill_tool.h>
#include <tools/find_tool.h>
#include <tools/ls_tool.h>
#include <tools/getdatetime_tool.h>
#include <tools/getinfo_tool.h>
#include <tools/memsearch_tool.h>
#include <tools/ripgrep.h>
#include <tools/mxc.h>
#include <tools/niubash.h>
#include <tools/tool.h>
#include <tools/search_tool.h>
#include <tools/task_tool.h>
#include <tools/todowrite_tool.h>
#include <tools/webfetch_tool.h>
#include <tools/write_tool.h>
#include <tools/edit_file_tool.h>
#include <tools/tool_utils.h>
#include <tools/websearch_tool.h>
#include <tools/web_utils.h>

namespace LlamaCpp {

namespace {

bool writeTextFile(const QString &absPath, const QString &content)
{
    QFile f(absPath);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate))
        return false;
    f.write(content.toUtf8());
    return true;
}

QString readTextFile(const QString &absPath)
{
    QFile f(absPath);
    if (!f.open(QIODevice::ReadOnly))
        return {};
    return QString::fromUtf8(f.readAll());
}

QString applyChunks(const QString &oldContent,
                    const QVector<Patch::UpdateChunk> &chunks,
                    const QString &filePath = QStringLiteral("test.txt"))
{
    QString newContent;
    const QString err = Patch::applyUpdateChunks(oldContent, chunks, filePath, newContent);
    if (!err.isEmpty())
        return QStringLiteral("<error: %1>").arg(err);
    return newContent;
}

QString applyEdits(const QString &content,
                   const QVector<QPair<QString, QString>> &edits,
                   bool replaceAll = false)
{
    QString newContent;
    const QString err = Tools::applyTextEdits(content, edits, replaceAll, newContent);
    if (!err.isEmpty())
        return QStringLiteral("<error: %1>").arg(err);
    return newContent;
}

Patch::UpdateChunk makeChunk(const QStringList &oldLines,
                             const QStringList &newLines,
                             const QString &context = {},
                             bool eof = false)
{
    Patch::UpdateChunk chunk;
    chunk.oldLines = oldLines;
    chunk.newLines = newLines;
    chunk.changeContext = context;
    chunk.endOfFile = eof;
    return chunk;
}

template <typename ToolT = ApplyPatchTool>
std::pair<QString, bool> runTool(const QJsonObject &args)
{
    QString output;
    bool ok = false;
    ToolT tool;
    tool.run(args,
             [&output, &ok](const QString &out, bool success) {
                 output = out;
                 ok = success;
             });
    return {output, ok};
}

// Runs an asynchronous (process-backed) tool such as bash / search / find
// and spins the event loop until its callback fires or waitMs is exceeded.
template <typename ToolT>
std::pair<QString, bool> runAsyncTool(ToolT &tool, const QJsonObject &args, int waitMs = 30000)
{
    QString output;
    bool ok = false;
    bool finished = false;
    tool.run(args,
             [&output, &ok, &finished](const QString &out, bool success) {
                 output = out;
                 ok = success;
                 finished = true;
             });

    QEventLoop loop;
    QTimer poll;
    poll.setInterval(10);
    QObject::connect(&poll, &QTimer::timeout, [&] { if (finished)
                                                         loop.quit(); });
    poll.start();
    QTimer::singleShot(waitMs, &loop, [&] { poll.stop();
                                            loop.quit(); });
    loop.exec();
    return {output, ok};
}

// Runs the (asynchronous) bash tool, spinning the event loop until done.
std::pair<QString, bool> runBashTool(const QJsonObject &args, int waitMs = 30000)
{
    Tools::BashTool tool;
    return runAsyncTool(tool, args, waitMs);
}

// The search / find tools spawn ripgrep; the process-based test cases only
// make sense when a ripgrep (system or downloaded) is available.
bool ripgrepAvailable()
{
    return !Tools::Ripgrep::resolvedPath().isEmpty();
}

// A stand-in for a tool served by the Qt Creator MCP server.
class FakeRemoteTool : public Tool
{
public:
    explicit FakeRemoteTool(const QString &name)
        : m_name(name)
    {}

    QString name() const override { return m_name; }
    QString toolDefinition() const override { return QStringLiteral("{}"); }
    QString oneLineSummary(const QJsonObject &) const override { return m_name; }
    void run(const QJsonObject &,
             std::function<void(const QString &, bool)> done) const override
    {
        done(QStringLiteral("ok"), true);
    }

private:
    QString m_name;
};

class FakeRemoteProvider : public LlamaCpp::RemoteToolProvider
{
public:
    QStringList toolNames() const override
    {
        return {QStringLiteral("remote_tool_a"), QStringLiteral("remote_tool_b")};
    }

    std::unique_ptr<Tool> createTool(const QString &name) const override
    {
        if (name == QLatin1String("remote_tool_a") || name == QLatin1String("remote_tool_b"))
            return std::make_unique<FakeRemoteTool>(name);
        return nullptr;
    }
};

// A minimal HTTP/1.1 server for the web_utils round-trip tests. It answers
// any request with \a body, except POST requests, where it echoes the
// request body back (so the tests can verify that posted data arrived).
class MiniHttpServer : public QTcpServer
{
public:
    MiniHttpServer(const QByteArray &body, const QByteArray &contentType,
                   int statusCode = 200, QObject *parent = nullptr)
        : QTcpServer(parent)
        , m_body(body)
        , m_contentType(contentType)
        , m_statusCode(statusCode)
    {}

    bool start(quint16 &port)
    {
        if (!listen(QHostAddress::LocalHost, 0))
            return false;
        port = serverPort();
        return true;
    }

protected:
    void incomingConnection(qintptr handle) override
    {
        auto *socket = new QTcpSocket(this);
        socket->setSocketDescriptor(handle);

        struct Pending : QObject
        {
            explicit Pending(QObject *parent) : QObject(parent) {}
            QByteArray data;
        };
        auto *pending = new Pending(socket);

        QObject::connect(socket,
                         &QTcpSocket::readyRead,
                         this,
                         [this, socket, pending]() {
                             pending->data.append(socket->readAll());
                             const int headerEnd = pending->data.indexOf("\r\n\r\n");
                             if (headerEnd < 0)
                                 return; // Headers not complete yet.

                             const QByteArray headers = pending->data.left(headerEnd);
                             const QByteArray request = pending->data.mid(headerEnd + 4);

                             qint64 contentLength = 0;
                             for (const QByteArray &line : headers.split('\n'))
                                 if (const QByteArray trimmed = line.trimmed();
                                      trimmed.toLower().startsWith("content-length:"))
                                     contentLength = trimmed.mid(15).trimmed().toLongLong();
                             if (request.size() < contentLength)
                                 return; // Body not complete yet.

                             const bool isPost = headers.startsWith("POST");
                             const QByteArray body =
                                 isPost ? request.left(contentLength) : m_body;
                             const QByteArray response =
                                 QStringLiteral("HTTP/1.1 %1 Response\r\n"
                                                "Content-Type: %2\r\n"
                                                "Content-Length: %3\r\n"
                                                "Connection: close\r\n"
                                                "\r\n")
                                     .arg(m_statusCode)
                                     .arg(isPost ? QStringLiteral("text/plain")
                                                : QString::fromLatin1(m_contentType),
                                          QString::number(body.size()))
                                     .toUtf8()
                                 + body;
                             socket->write(response);
                             socket->disconnectFromHost();
                         });
    }

private:
    QByteArray m_body;
    QByteArray m_contentType;
    int m_statusCode = 200;
};

struct WebResult
{
    QByteArray body;
    QString contentType;
    int statusCode = 0;
    QString error;
    bool finished = false;
};

// Launches an httpGet/httpPost call and spins the event loop until its
// callback fires or waitMs is exceeded.
WebResult runHttpCall(std::function<void(Tools::HttpResponseCallback)> launch, int waitMs = 10000)
{
    WebResult result;
    launch([&result](const QByteArray &body,
                     const QString &contentType,
                     int statusCode,
                     const QString &error) {
        result.body = body;
        result.contentType = contentType;
        result.statusCode = statusCode;
        result.error = error;
        result.finished = true;
    });

    QEventLoop loop;
    QTimer poll;
    poll.setInterval(10);
    QObject::connect(&poll, &QTimer::timeout, [&] {
        if (result.finished)
            loop.quit();
    });
    poll.start();
    QTimer::singleShot(waitMs, &loop, [&] {
        poll.stop();
        loop.quit();
    });
    loop.exec();
    return result;
}

} // namespace

class LlamaToolsTest : public QObject
{
    Q_OBJECT
private slots:
    void initTestCase();
    void cleanupTestCase();

    // Patch::parse
    void parse_addFile();
    void parse_addUpdateDelete();
    void parse_move();
    void parse_missingMarkers();
    void parse_missingMarkersTolerated();
    void parse_updateWithoutChunks();
    void parse_updateUnifiedHeader();
    void parse_emptyEnvelope();
    void parse_addFileMissingPrefixTolerated();
    void parse_addFileStarLines();
    void parse_addFileBlankLineTolerated();
    void parse_crlfTolerated();
    void parse_chunkInvalidLine();

    // Patch::applyUpdateChunks
    void match_exact();
    void match_trailingWhitespace();
    void match_unicodeNormalized();
    void match_contextDisambiguates();
    void match_endOfFileAnchor();
    void match_pureInsertion();
    void match_trailingBlankLineTolerance();
    void match_outOfOrderFails();
    void match_bomPreserved();
    void match_notFound();
    void match_contextNotFound();
    void match_closestMatchHint();
    void match_outOfOrderHint();

    // Patch::unifiedDiff
    void unifiedDiff_basic();
    void unifiedDiff_identical();
    void unifiedDiff_insertionAndDeletionHeaders();
    void unifiedDiff_separateHunks();
    void unifiedDiff_cap();
    void normalizeForDiff_basic();

    // ApplyPatchTool::run
    void tool_fullPatch();
    void tool_updateUnifiedHeader();
    void tool_addFileInStartupProject();
    void absoluteWorkingPath_noGeneralDirFallback();
    void tool_addMarkdownFile();
    void tool_move();
    void tool_updateSameFileTwice();
    void tool_updateNoChanges();
    void tool_emptyPatchText();
    void tool_invalidFormat();
    void tool_emptyEnvelope();
    void tool_updateMissingFile();
    void tool_atomicFailure();
    void tool_toolDefinition();
    void tool_oneLineSummary();
    void tool_streamingSummary_empty();
    void tool_streamingSummary_addFile();
    void tool_streamingSummary_updateFile();
    void tool_streamingSummary_moveFile();
    void tool_streamingSummary_moveAfterHunkIgnored();
    void tool_streamingSummary_deleteFile();
    void tool_streamingSummary_firstSectionWins();
    void tool_detailsMarkdown();

    // EditFileTool
    void editfile_exact();
    void editfile_multipleEdits();
    void editfile_multiline();
    void editfile_uniqueError();
    void editfile_replaceAll();
    void editfile_notFound();
    void editfile_notFoundDiagnostic();
    void editfile_noChange();
    void editfile_emptyOldText();
    void editfile_overlap();
    void editfile_fuzzyUnicode();
    void editfile_fuzzyTrailingWhitespace();
    void editfile_crlf();
    void editfile_bom();
    void editfile_missingFile();
    void editfile_emptyEdits();
    void editfile_toolDefinition();
    void editfile_summaries();

    // WriteTool
    void write_newFile();
    void write_relativePathInStartupProject();
    void write_nestedDirs();
    void write_overwrite();
    void write_missingPath();
    void write_missingContent();
    void write_markdownContent();
    void write_parentIsFile();
    void write_toolDefinition();
    void write_summaries();
    void write_sourceLocations();

    // codeFence / summaryPreview / truncatedPreview
    void codeFence_escaping();
    void codeSpan_escaping();
    void preview_truncatedPreview();
    void preview_defaultLineCount();
    void preview_diagramFilesHaveNoPreview();
    void preview_bashTail();
    void preview_bashShort();
    void preview_editDiff();
    void preview_todoBase();

    // TodoWriteTool
    void todowrite_ok();
    void todowrite_slidingWindow();
    void todowrite_emptyList();
    void todowrite_emptyContent();
    void todowrite_unknownStatus();
    void todowrite_twoInProgress();
    void todowrite_toolDefinition();
    void todowrite_summaries();

    // WebFetchTool
    void webfetch_normalizeUrl();
    void webfetch_htmlToMarkdown();
    void webfetch_htmlToText();
    void webfetch_toolDefinition();
    void webfetch_summaries();

    // WebUtils (task-tree based HTTP)
    void webutils_httpGet();
    void webutils_httpStatusCode();
    void webutils_httpPost();
    void webutils_httpGetTooLarge();

    // WebSearchTool
    void websearch_parseBraveResults();
    void websearch_parseTavilyResults();
    void websearch_parseSearxngResults();
    void websearch_searxngSearchUrl();
    void websearch_toolDefinition();
    void websearch_isConfigured();
    void websearch_summaries();
    void websearch_exaEndpointUrl();
    void websearch_parseMcpResponse();
    void websearch_parseMcpResponseSse();
    void websearch_parseGoogleResults();
    void websearch_parseDuckDuckGoResults();
    void websearch_duckDuckGoResultUrl();
    void websearch_formatResults();

    // BashTool
    void bash_run();
    void bash_stderrMerged();
    void bash_nonZeroExit();
    void bash_missingWorkdir();
    void bash_emptyCommand();
    void bash_timeout();
    void bash_sandbox();
    void bash_sandboxWithStub();
    void bash_sandboxDenyRead();
    void bash_sandboxNetwork();
    void bashLiveOutputHandlerLifetime();
    void streamingToolCallAggregation();
    void toolResultOrdering();
    void toolCallInfoForMessage();
    void displayMessagesForLeaf();
    void sandboxFileTools();
    void projectSandboxOverride();
    void sandboxWorkingDirectoryOverride();
    void windowsSandboxSpecProbeFailed();
    void windowsSandboxSpecUnavailable();
    void windowsSandboxSpec();
    void linuxSandboxSpecUnavailable();
    void linuxSandboxSpecProbeFailed();
    void linuxSandboxSpecProbeOk();
    void quoteWindowsArgumentRules();
    void sandboxPathCovers();
    void sandboxPathTraversal();
    void sandboxProtectedWrites();
    void sandboxSecretPaths();
    void sandboxSymlinkEscape();
    void sandboxApplyPatchMoveSource();
    void sandboxEnvironmentFilter();
    void sandboxSettingsHelpers();
    void sandboxWritableDirFileTools();
    void windowsSandboxSpecExtraDirs();
    void windowsShellInstallRootLayout();
    void webutils_isPublicAddress();
    void webfetch_refusesLocalAddresses();
    void bash_truncation();
    void bash_summaries();
    void bash_detailsMarkdown();

    // TaskTool
    void task_toolDefinition();
    void task_summaries();
    void task_toolsFor();
    void task_systemPrompt();
    void task_finalReport();

    // ThinkingSectionParser
    void thinkingSectionParser_legacySplit();

    // SearchTool
    void search_toolDefinition();
    void search_run();
    void search_noMatches();
    void search_limit();
    void search_context();
    void search_ignoresGitDir();
    void search_findsDotfiles();
    void search_badPath();
    void search_summaries();

    // FindTool
    void find_toolDefinition();
    void find_run();
    void find_noMatches();
    void find_limit();
    void find_dotfiles();
    void find_badPath();
    void find_summaries();

    // LsTool
    void ls_toolDefinition();
    void ls_run();
    void ls_emptyDir();
    void ls_limit();
    void ls_badPath();
    void ls_summaries();

    // GetDatetimeTool
    void getdatetime_toolDefinition();
    void getdatetime_run();

    // GetInfoTool
    void getinfo_toolDefinition();
    void getinfo_run();

    // Ripgrep (download module)
    void ripgrep_metadata();
    void ripgrep_resolvedPath();

    // McpServerConfig (configured MCP servers, settings JSON)
    void mcpserverconfig_jsonRoundTrip();
    void mcpserverconfig_invalidEntriesSkipped();
    void mcpserverconfig_stdioRoundTrip();
    void mcpserverconfig_cursorFormatImport();
    // McpClient over stdio (the fake MCP server fixture)
    void mcpstdio_client();
    void mcpstdio_sandboxedClient();
    void mcpstdio_permanentFailureRetry();
    // macOS Seatbelt profile (shared by the bash tool and stdio MCP servers)
    void macossandbox_profile();

    // McpTool (MCP server tools)
    void mcptool_toolDefinition();
    void mcptool_oneLineSummary();
    void mcptool_streamingSummary();
    void mcptool_detailsMarkdown();

    // Factory registration
    void factory_applyPatch();
    void factory_webTools();
    void factory_task();
    void factory_searchFind();
    void factory_infoTools();
    void factory_remoteProvider();

    // ChatManager::messageToMarkdown
    void messageToMarkdown_userAssistant();
    void messageToMarkdown_thinkingSection();
    void messageToMarkdown_toolCall();
    void messageToMarkdown_parallelToolCallMatch();
    void messageToMarkdown_toolOnlyAssistant();
    void messageToMarkdown_embedsCachedMermaidSvg();
    void messageToMarkdown_embedsCachedMathSvg();
    void messageToMarkdown_leavesUncachedDiagramsAlone();

    // ChatManager::sanitizeConversationName
    void sanitizeConversationName_singleLine();
    void sanitizeConversationName_lengthCap();

    // ChatManager thinking levels (llama.cpp web UI parity)
    void thinkingLevels_menuModes();
    void thinkingPayload_budgetMode();
    void thinkingPayload_templateMode();
    void thinkingPayload_resolution();
    void thinkingPayload_auxiliary();

    // HtmlExporter
    void htmlExport_conversationDocument();
    void htmlExport_messageDocument();
    void htmlExport_userAssistant();
    void htmlExport_codeBlockHighlighted();
    void htmlExport_toolCall();
    void htmlExport_thinkingSection();
    void htmlExport_embedsCachedDiagrams();

    // Project instructions (AGENTS.md / CLAUDE.md)
    void projectInstructions_candidatePriority();
    void projectInstructions_walksToGitRoot();
    void projectInstructions_stopsAtGitRoot();
    void projectInstructions_noGitOnlyProjectDir();
    void projectInstructions_content();
    void projectInstructions_truncation();

    // Skills (scanner + prompt formatting)
    void skills_scanBasic();
    void skills_scanNestedAndRootFiles();
    void skills_scanSkillRootStopsRecursion();
    void skills_scanValidationAndCollisions();
    void skills_scanDisableModelInvocation();
    void skills_formatForPrompt();
    void skills_enabledSkillsFiltering();
    void skillTool_loadsSkill();
    void skillTool_truncatesLongContent();
    void skillTool_unknownSkill();

    // ReadFileTool limits
    void readfile_rangeContinuationHint();
    void readfile_detailsMarkdown();
    void readfile_wholeFileCap();
    void readfile_byteCap();
    void readfile_emptyFile();

    // ReadFileTool image support / tool result image helpers
    void readfile_imageAttachment();
    void readfile_imageTooLarge();
    void toolImage_wrapSplitRoundTrip();
    void toolImage_textFromContentParts();

    // EditFileTool argument tolerance / result
    void editfile_editsAsJsonString();
    void editfile_editsAsObject();
    void editfile_legacyTopLevel();
    void editfile_resultContainsDiff();
    void editfile_crlfEditTexts();
    void editfile_sourceLocations();
    void applypatch_updateResultContainsDiff();
    void applypatch_multiSectionUpdateDiff();
    void applypatch_caseVariantPathsMergeDiff();
    void applypatch_sourceLocations();
    void patch_firstChangedLines();

    // repairJson (string-literal repair for small-model tool arguments)
    void repairJson_controlChars();
    void repairJson_invalidEscapes();
    void repairJson_validUnchanged();
    void repairJson_structureNotFixed();

    // Repeated-call loop detection (toolCallSignature + ToolCallLoopDetector)
    void toolCallSignature_normalization();
    void toolCallSignature_malformedFallback();
    void toolCallLoopDetector_occurrenceCounts();
    void toolCallLoopDetector_windowEviction();
    void callSimilarity_nearDuplicatesAndDistinct();
    void toolCallLoopDetector_clusterSize();

    // Memory search (FTS5 index over past conversations + tool)
    void memoryIndex_chunkContent();
    void memoryIndex_matchExpression();
    void memoryIndex_search();
    void memorySearchTool_endToEnd();

    void modelLogoPixmap_paintsRequestedColor();
    void modelLogoPixmap_fallbackIsLlamaMark();
};

static QTemporaryDir *gTempDir = nullptr;

void LlamaToolsTest::initTestCase()
{
    gTempDir = new QTemporaryDir;
    QVERIFY2(gTempDir->isValid(), "Failed to create temporary directory");
    Core::DocumentManager::setProjectsDirectory(Utils::FilePath::fromString(gTempDir->path()));
}

void LlamaToolsTest::cleanupTestCase()
{
    ProjectExplorer::ProjectManager::resetStartupProject();
    delete gTempDir;
    gTempDir = nullptr;
}

// ============================================================================
// Patch::parse
// ============================================================================

void LlamaToolsTest::parse_addFile()
{
    const QString patchText = QStringLiteral(
        "*** Begin Patch\n"
        "*** Add File: test.txt\n"
        "+Hello World\n"
        "*** End Patch");

    QVector<Patch::Hunk> hunks;
    QCOMPARE(Patch::parse(patchText, hunks), QString());
    QCOMPARE(hunks.size(), 1);
    QCOMPARE(hunks.first().type, Patch::HunkType::Add);
    QCOMPARE(hunks.first().path, QString("test.txt"));
    QCOMPARE(hunks.first().contents, QString("Hello World"));
}

void LlamaToolsTest::parse_addUpdateDelete()
{
    const QString patchText = QStringLiteral(
        "*** Begin Patch\n"
        "*** Add File: add.txt\n"
        "+added\n"
        "*** Update File: update.txt\n"
        "@@ section\n"
        "-old\n"
        "+new\n"
        "*** Delete File: delete.txt\n"
        "*** End Patch");

    QVector<Patch::Hunk> hunks;
    QCOMPARE(Patch::parse(patchText, hunks), QString());
    QCOMPARE(hunks.size(), 3);

    QCOMPARE(hunks[0].type, Patch::HunkType::Add);
    QCOMPARE(hunks[0].path, QString("add.txt"));
    QCOMPARE(hunks[0].contents, QString("added"));

    QCOMPARE(hunks[1].type, Patch::HunkType::Update);
    QCOMPARE(hunks[1].path, QString("update.txt"));
    QCOMPARE(hunks[1].chunks.size(), 1);
    QCOMPARE(hunks[1].chunks.first().oldLines, QStringList({"old"}));
    QCOMPARE(hunks[1].chunks.first().newLines, QStringList({"new"}));
    QCOMPARE(hunks[1].chunks.first().changeContext, QString("section"));
    QVERIFY(!hunks[1].chunks.first().endOfFile);

    QCOMPARE(hunks[2].type, Patch::HunkType::Delete);
    QCOMPARE(hunks[2].path, QString("delete.txt"));
}

void LlamaToolsTest::parse_move()
{
    const QString patchText = QStringLiteral(
        "*** Begin Patch\n"
        "*** Update File: old/name.txt\n"
        "*** Move to: renamed/name.txt\n"
        "@@\n"
        "-old content\n"
        "+new content\n"
        "*** End Patch");

    QVector<Patch::Hunk> hunks;
    QCOMPARE(Patch::parse(patchText, hunks), QString());
    QCOMPARE(hunks.size(), 1);
    QCOMPARE(hunks.first().type, Patch::HunkType::Update);
    QCOMPARE(hunks.first().path, QString("old/name.txt"));
    QCOMPARE(hunks.first().movePath, QString("renamed/name.txt"));
}

void LlamaToolsTest::parse_missingMarkers()
{
    QVector<Patch::Hunk> hunks;
    const QString error = Patch::parse(QStringLiteral("just some text"), hunks);
    QVERIFY(!error.isEmpty());
    QVERIFY(error.contains("Begin/End"));
    QVERIFY(hunks.isEmpty());
}

void LlamaToolsTest::parse_missingMarkersTolerated()
{
    // The model forgot the envelope markers - the parser must still accept it.
    const QString patchText = QStringLiteral("*** Add File: x.txt\n+hi");

    QVector<Patch::Hunk> hunks;
    QCOMPARE(Patch::parse(patchText, hunks), QString());
    QCOMPARE(hunks.size(), 1);
    QCOMPARE(hunks.first().type, Patch::HunkType::Add);
    QCOMPARE(hunks.first().contents, QString("hi"));
}

void LlamaToolsTest::parse_updateWithoutChunks()
{
    const QString patchText = QStringLiteral(
        "*** Begin Patch\n"
        "*** Update File: update.txt\n"
        "*** End Patch");

    QVector<Patch::Hunk> hunks;
    const QString error = Patch::parse(patchText, hunks);
    QVERIFY(!error.isEmpty());
    QVERIFY(error.contains("at least one @@ chunk"));
}

void LlamaToolsTest::parse_updateUnifiedHeader()
{
    // A unified-diff-style @@ header: the line ranges are dropped, only the
    // trailing context (if any) is kept.
    const QString patchText = QStringLiteral(
        "*** Begin Patch\n"
        "*** Update File: app.py\n"
        "@@ -2,2 +2,2 @@ def greet():\n"
        "     x = 1\n"
        "-    print(\"Hi\")\n"
        "+    print(\"Hello, world!\")\n"
        "*** End Patch");

    QVector<Patch::Hunk> hunks;
    QCOMPARE(Patch::parse(patchText, hunks), QString());
    QCOMPARE(hunks.size(), 1);
    QCOMPARE(hunks.first().type, Patch::HunkType::Update);
    QCOMPARE(hunks.first().chunks.size(), 1);
    const auto &chunk = hunks.first().chunks.first();
    QCOMPARE(chunk.changeContext, QStringLiteral("def greet():"));
    QCOMPARE(chunk.oldLines, QStringList({QStringLiteral("    x = 1"), QStringLiteral("    print(\"Hi\")")}));
    QCOMPARE(chunk.newLines, QStringList({QStringLiteral("    x = 1"), QStringLiteral("    print(\"Hello, world!\")")}));

    // Without a trailing context the changeContext must be empty - the old
    // behavior would have kept "-1,3 +1,4 @@" as the context.
    const QString patchText2 = QStringLiteral(
        "*** Begin Patch\n"
        "*** Update File: list.txt\n"
        "@@ -1,3 +1,4 @@\n"
        "+new\n"
        "*** End Patch");

    QVector<Patch::Hunk> hunks2;
    QCOMPARE(Patch::parse(patchText2, hunks2), QString());
    QCOMPARE(hunks2.first().chunks.size(), 1);
    QCOMPARE(hunks2.first().chunks.first().changeContext, QString());
    QCOMPARE(hunks2.first().chunks.first().newLines, QStringList({QStringLiteral("new")}));
}

void LlamaToolsTest::parse_emptyEnvelope()
{
    const QString patchText = QStringLiteral("*** Begin Patch\n*** End Patch");

    QVector<Patch::Hunk> hunks;
    const QString error = Patch::parse(patchText, hunks);
    QVERIFY(!error.isEmpty());
    QVERIFY(error.contains("no hunks"));
}

void LlamaToolsTest::parse_addFileMissingPrefixTolerated()
{
    // A content line without the '+' prefix is kept as file content rather
    // than rejected or silently dropped.
    const QString patchText = QStringLiteral(
        "*** Begin Patch\n"
        "*** Add File: test.txt\n"
        "+first\n"
        "missing plus prefix\n"
        "+last\n"
        "*** End Patch");

    QVector<Patch::Hunk> hunks;
    QCOMPARE(Patch::parse(patchText, hunks), QString());
    QCOMPARE(hunks.first().contents, QString("first\nmissing plus prefix\nlast"));
}

void LlamaToolsTest::parse_addFileStarLines()
{
    // Lines starting with '*' (comments, markdown emphasis) are content, not
    // section markers; only "*** " starts a new section.
    const QString patchText = QStringLiteral(
        "*** Begin Patch\n"
        "*** Add File: doc.md\n"
        "+/**\n"
        " * doxygen comment\n"
        "+*/\n"
        "***bold*** text\n"
        "*** End Patch");

    QVector<Patch::Hunk> hunks;
    QCOMPARE(Patch::parse(patchText, hunks), QString());
    QCOMPARE(hunks.first().contents, QString("/**\n * doxygen comment\n*/\n***bold*** text"));
}

void LlamaToolsTest::parse_crlfTolerated()
{
    // CRLF line endings must not leak into the content.
    const QString patchText = QStringLiteral(
        "*** Begin Patch\r\n"
        "*** Add File: test.txt\r\n"
        "+first\r\n"
        "second\r\n"
        "*** End Patch\r\n");

    QVector<Patch::Hunk> hunks;
    QCOMPARE(Patch::parse(patchText, hunks), QString());
    QCOMPARE(hunks.first().contents, QString("first\nsecond"));
}

void LlamaToolsTest::parse_addFileBlankLineTolerated()
{
    // An empty line in an Add File section stands for an empty file line.
    const QString patchText = QStringLiteral(
        "*** Begin Patch\n"
        "*** Add File: test.txt\n"
        "+a\n"
        "\n"
        "+b\n"
        "*** End Patch");

    QVector<Patch::Hunk> hunks;
    QCOMPARE(Patch::parse(patchText, hunks), QString());
    QCOMPARE(hunks.first().contents, QString("a\n\nb"));
}

void LlamaToolsTest::parse_chunkInvalidLine()
{
    const QString patchText = QStringLiteral(
        "*** Begin Patch\n"
        "*** Update File: test.txt\n"
        "@@\n"
        "-old\n"
        "x not a valid change line\n"
        "+new\n"
        "*** End Patch");

    QVector<Patch::Hunk> hunks;
    const QString error = Patch::parse(patchText, hunks);
    QVERIFY(!error.isEmpty());
    QVERIFY(error.contains("Invalid update chunk line"));
    QVERIFY(hunks.isEmpty());
}

// ============================================================================
// Patch::applyUpdateChunks
// ============================================================================

void LlamaToolsTest::match_exact()
{
    const QString result
        = applyChunks(QStringLiteral("line1\nold\nline3"), {makeChunk({"old"}, {"new"})});
    QCOMPARE(result, QString("line1\nnew\nline3\n"));
}

void LlamaToolsTest::match_trailingWhitespace()
{
    const QString result = applyChunks(QStringLiteral("line1  \nline2\nline3   \n"),
                                       {makeChunk({"line2"}, {"changed"})});
    QCOMPARE(result, QString("line1  \nchanged\nline3   \n"));
}

void LlamaToolsTest::match_unicodeNormalized()
{
    const QString original = QStringLiteral("He said \u201Chello\u201D\nsome\u2014dash\nend\n");
    const QString result = applyChunks(original,
                                       {makeChunk({QStringLiteral("He said \"hello\"")},
                                                  {QStringLiteral("He said \"hi\"")})});
    QCOMPARE(result, QString("He said \"hi\"\nsome\u2014dash\nend\n"));
}

void LlamaToolsTest::match_contextDisambiguates()
{
    const QString original = QStringLiteral("fn a\nx=10\ny=2\nfn b\nx=10\ny=20\n");
    const QString result = applyChunks(original, {makeChunk({"x=10"}, {"x=11"}, "fn b")});
    QCOMPARE(result, QString("fn a\nx=10\ny=2\nfn b\nx=11\ny=20\n"));
}

void LlamaToolsTest::match_endOfFileAnchor()
{
    const QString original = QStringLiteral("start\nmarker\nmiddle\nmarker\nend\n");
    const QString result
        = applyChunks(original, {makeChunk({"marker", "end"}, {"marker-changed", "end"}, {}, true)});
    QCOMPARE(result, QString("start\nmarker\nmiddle\nmarker-changed\nend\n"));
}

void LlamaToolsTest::match_pureInsertion()
{
    const QString result = applyChunks(QStringLiteral("a\nb\n"), {makeChunk({}, {"x"})});
    QCOMPARE(result, QString("a\nb\nx\n"));
}

void LlamaToolsTest::match_trailingBlankLineTolerance()
{
    // The chunk carries a trailing blank context line the file does not have
    // (missing final newline) - it must still match.
    const QString result
        = applyChunks(QStringLiteral("x\n"), {makeChunk({"x", ""}, {"y", ""})});
    QCOMPARE(result, QString("y\n"));
}

void LlamaToolsTest::match_outOfOrderFails()
{
    // Chunks must appear in file order: after matching "4" the search
    // cursor is past "2", so the second chunk must fail.
    const QString result
        = applyChunks(QStringLiteral("1\n2\n3\n4\n"),
                      {makeChunk({"4"}, {"44"}), makeChunk({"2"}, {"22"})});
    QVERIFY(result.startsWith("<error:"));
    QVERIFY(result.contains("Failed to find expected lines"));
}

void LlamaToolsTest::match_bomPreserved()
{
    const QString result
        = applyChunks(QString(QChar(0xFEFF)) + "a\nb\n", {makeChunk({"b"}, {"c"})});
    QCOMPARE(result, QString(QString(QChar(0xFEFF)) + "a\nc\n"));
}

void LlamaToolsTest::match_notFound()
{
    const QString result = applyChunks(QStringLiteral("foo\n"), {makeChunk({"bar"}, {"baz"})});
    QVERIFY(result.startsWith("<error:"));
    QVERIFY(result.contains("Failed to find expected lines"));
}

void LlamaToolsTest::match_contextNotFound()
{
    const QString result = applyChunks(QStringLiteral("foo\n"), {makeChunk({"foo"}, {"bar"}, "nope")});
    QVERIFY(result.startsWith("<error:"));
    QVERIFY(result.contains("Failed to find context"));
}

void LlamaToolsTest::match_closestMatchHint()
{
    // The chunk almost matches (typo in the middle line) - the error should
    // point at the closest match and the first differing line.
    const QString result = applyChunks(QStringLiteral("alpha\nbeta\ngamma\ndelta\n"),
                                       {makeChunk({"alpha", "bett", "gamma"}, {"A"})});
    QVERIFY(result.startsWith("<error:"));
    QVERIFY(result.contains("Failed to find expected lines"));
    QVERIFY(result.contains("Closest match at line 1"));
    QVERIFY(result.contains("1 of 3 lines matched"));
    QVERIFY(result.contains("bett"));
    QVERIFY(result.contains("beta"));
}

void LlamaToolsTest::match_outOfOrderHint()
{
    // The second chunk matches, but before the first one - the error should
    // say the hunks are out of file order instead of a bare "not found".
    const QString result = applyChunks(QStringLiteral("first\nA\nmiddle\nB\nlast\n"),
                                       {makeChunk({"B"}, {"2"}), makeChunk({"A"}, {"1"})});
    QVERIFY(result.startsWith("<error:"));
    QVERIFY(result.contains("in file order"));
    QVERIFY(result.contains("line 2"));
}

// ============================================================================
// Patch::unifiedDiff
// ============================================================================

void LlamaToolsTest::unifiedDiff_basic()
{
    // A single changed line in the middle: one hunk with 3 context lines and
    // correct @@ numbers.
    const QString diff = Patch::unifiedDiff(QStringLiteral("a\nb\nc\nd\n"),
                                            QStringLiteral("a\nB\nc\nd\n"));
    QCOMPARE(diff, QStringLiteral("@@ -1,4 +1,4 @@\n"
                                  " a\n"
                                  "-b\n"
                                  "+B\n"
                                  " c\n"
                                  " d"));

    // A change at the very top anchors the hunk at line 1.
    QCOMPARE(Patch::unifiedDiff(QStringLiteral("x\ny\n"), QStringLiteral("X\ny\n")),
             QStringLiteral("@@ -1,2 +1,2 @@\n-x\n+X\n y"));
}

void LlamaToolsTest::unifiedDiff_identical()
{
    QCOMPARE(Patch::unifiedDiff(QStringLiteral("a\nb\n"), QStringLiteral("a\nb\n")), QString());
    // Identical after line-ending normalization is still a change (the tool
    // feeds both sides LF-normalized, but the function itself is exact).
    QVERIFY(!Patch::unifiedDiff(QStringLiteral("a\r\n"), QStringLiteral("a\n")).isEmpty());
}

void LlamaToolsTest::unifiedDiff_insertionAndDeletionHeaders()
{
    // Pure insertion: the old side count is 0, anchored on the line before.
    QCOMPARE(Patch::unifiedDiff(QStringLiteral("a\nc\n"), QStringLiteral("a\nb\nc\n")),
             QStringLiteral("@@ -1,2 +1,3 @@\n a\n+b\n c"));
    // Pure deletion at the end.
    QCOMPARE(Patch::unifiedDiff(QStringLiteral("a\nb\n"), QStringLiteral("a\n")),
             QStringLiteral("@@ -1,2 +1,1 @@\n a\n-b"));
    // A brand-new file (empty old side): the old side anchors on line 0.
    QCOMPARE(Patch::unifiedDiff(QString(), QStringLiteral("a\nb\n")),
             QStringLiteral("@@ -0,0 +1,2 @@\n+a\n+b"));
}

void LlamaToolsTest::unifiedDiff_separateHunks()
{
    // Two changes far apart produce two hunks; changes whose contexts would
    // overlap (a gap of at most 2*contextLines unchanged lines) merge into one.
    const QString oldText = QStringLiteral("1\n2\n3\n4\n5\n6\n7\n8\n9\n10\n11\n12\n13\n");
    const QString newText = QStringLiteral("1\nX\n3\n4\n5\n6\n7\n8\n9\n10\n11\nY\n13\n");
    const QStringList hunks = Patch::unifiedDiff(oldText, newText)
                                      .split(QLatin1Char('\n'));
    int headers = 0;
    for (const QString &line : hunks) {
        if (line.startsWith(QLatin1String("@@")))
            ++headers;
    }
    QCOMPARE(headers, 2);

    // Within the merge distance (a gap of 2*contextLines unchanged lines):
    // one hunk.
    const QString nearOld = QStringLiteral("1\n2\n3\n4\n5\n6\n7\n8\n9\n10\n");
    const QString nearNew = QStringLiteral("1\nX\n3\n4\n5\n6\n7\n8\nY\n10\n");
    int nearHeaders = 0;
    for (const QString &line : Patch::unifiedDiff(nearOld, nearNew).split(QLatin1Char('\n'))) {
        if (line.startsWith(QLatin1String("@@")))
            ++nearHeaders;
    }
    QCOMPARE(nearHeaders, 1);
}

void LlamaToolsTest::unifiedDiff_cap()
{
    // A large change is capped at maxLines, with a truncation note.
    QString oldText;
    QString newText;
    for (int i = 0; i < 200; ++i) {
        oldText += QStringLiteral("line%1\n").arg(i);
        newText += QStringLiteral("line%1 changed\n").arg(i);
    }
    const QString diff = Patch::unifiedDiff(oldText, newText, 3, 20);
    const QStringList lines = diff.split(QLatin1Char('\n'));
    QVERIFY(lines.size() <= 21); // cap + the note line
    QVERIFY(diff.contains(QStringLiteral("truncated")));
}

void LlamaToolsTest::normalizeForDiff_basic()
{
    QCOMPARE(Patch::normalizeForDiff(QStringLiteral("a\r\nb\r\n")),
             QStringLiteral("a\nb\n"));
    QCOMPARE(Patch::normalizeForDiff(QChar(0xFEFF) + QStringLiteral("a\n")),
             QStringLiteral("a\n"));
    // Lone CR and mid-text BOM are left alone.
    QCOMPARE(Patch::normalizeForDiff(QStringLiteral("a\rb")), QStringLiteral("a\rb"));
}

// ============================================================================
// ApplyPatchTool::run
// ============================================================================

void LlamaToolsTest::tool_addFileInStartupProject()
{
    // Same resolution rule as write: a patch that adds a file with a
    // relative path must create it inside the startup project.
    const Utils::FilePath projectDir = Utils::FilePath::fromString(gTempDir->filePath("myproject"));
    QVERIFY(projectDir.ensureWritableDir());
    ProjectExplorer::ProjectManager::setStartupProject(projectDir.toFSPathString());

    QJsonObject args;
    args[QStringLiteral("patchText")] = QStringLiteral(
        "*** Begin Patch\n"
        "*** Add File: src/added.txt\n"
        "+added\n"
        "*** End Patch");

    auto [output, ok] = runTool(args);
    QVERIFY2(ok, qPrintable(output));

    QCOMPARE(readTextFile(projectDir.pathAppended("src/added.txt").toFSPathString()),
             QString("added\n"));
    QVERIFY(!QFile::exists(gTempDir->filePath("src/added.txt")));

    ProjectExplorer::ProjectManager::resetStartupProject();
}

void LlamaToolsTest::absoluteWorkingPath_noGeneralDirFallback()
{
    // Relative paths resolve against the working dir (the open project's dir),
    // never the default projects dir - even when the file exists only there.
    const Utils::FilePath projectDir = Utils::FilePath::fromString(gTempDir->filePath("fallbackproj"));
    QVERIFY(projectDir.ensureWritableDir());
    ProjectExplorer::ProjectManager::setStartupProject(projectDir.toFSPathString());

    writeTextFile(projectDir.pathAppended("shared.txt").toFSPathString(), "project\n");
    writeTextFile(gTempDir->filePath("shared.txt"), "general\n");
    writeTextFile(gTempDir->filePath("general-only.txt"), "general\n");

    QCOMPARE(absoluteWorkingPath(Utils::FilePath::fromUserInput("shared.txt")),
             projectDir.pathAppended("shared.txt"));
    // No fallback: a file that exists only in the default projects
    // directory stays in the working directory and is reported missing
    // there, not read from the other place.
    QCOMPARE(absoluteWorkingPath(Utils::FilePath::fromUserInput("general-only.txt")),
             projectDir.pathAppended("general-only.txt"));
    // A file about to be created (write, apply_patch add) lands there too.
    QCOMPARE(absoluteWorkingPath(Utils::FilePath::fromUserInput("new.txt")),
             projectDir.pathAppended("new.txt"));

    ProjectExplorer::ProjectManager::resetStartupProject();
}

void LlamaToolsTest::tool_fullPatch()
{
    writeTextFile(gTempDir->filePath("delete.txt"), "to delete\n");
    writeTextFile(gTempDir->filePath("modify.txt"), "line1\nline2\n");

    const QString patchText = QStringLiteral(
        "*** Begin Patch\n"
        "*** Add File: nested/new.txt\n"
        "+created\n"
        "*** Delete File: delete.txt\n"
        "*** Update File: modify.txt\n"
        "@@\n"
        "-line2\n"
        "+changed\n"
        "*** End Patch");

    QJsonObject args;
    args["patchText"] = patchText;

    auto [output, ok] = runTool(args);
    QVERIFY2(ok, qPrintable(output));
    QVERIFY(output.contains("A nested/new.txt"));
    QVERIFY(output.contains("D delete.txt"));
    QVERIFY(output.contains("M modify.txt"));

    QCOMPARE(readTextFile(gTempDir->filePath("nested/new.txt")), QString("created\n"));
    QVERIFY(!QFile::exists(gTempDir->filePath("delete.txt")));
    QCOMPARE(readTextFile(gTempDir->filePath("modify.txt")), QString("line1\nchanged\n"));
}

void LlamaToolsTest::tool_updateUnifiedHeader()
{
    // Regression: ignore unified-diff-style line ranges in the @@ header,
    // even when they are wrong (they used to break context lookup).
    writeTextFile(gTempDir->filePath("unified.txt"), "a\nb\nc\n");

    const QString patchText = QStringLiteral(
        "*** Begin Patch\n"
        "*** Update File: unified.txt\n"
        "@@ -2,2 +2,2 @@\n"
        "-b\n"
        "+B\n"
        "*** End Patch");

    QJsonObject args;
    args[QStringLiteral("patchText")] = patchText;

    auto [output, ok] = runTool(args);
    QVERIFY2(ok, qPrintable(output));
    QVERIFY(!output.contains("Failed to find context"));
    QCOMPARE(readTextFile(gTempDir->filePath("unified.txt")), QString("a\nB\nc\n"));

    // A wrong count in the range must not matter either.
    const QString patchText2 = QStringLiteral(
        "*** Begin Patch\n"
        "*** Update File: unified.txt\n"
        "@@ -1,99 +1,99 @@\n"
        "-c\n"
        "+C\n"
        "*** End Patch");

    QJsonObject args2;
    args2[QStringLiteral("patchText")] = patchText2;

    auto [output2, ok2] = runTool(args2);
    QVERIFY2(ok2, qPrintable(output2));
    QCOMPARE(readTextFile(gTempDir->filePath("unified.txt")), QString("a\nB\nC\n"));
}

void LlamaToolsTest::tool_move()
{
    writeTextFile(gTempDir->filePath("a.txt"), "old content\n");

    const QString patchText = QStringLiteral(
        "*** Begin Patch\n"
        "*** Update File: a.txt\n"
        "*** Move to: dir/b.txt\n"
        "@@\n"
        "-old content\n"
        "+new content\n"
        "*** End Patch");

    QJsonObject args;
    args["patchText"] = patchText;

    auto [output, ok] = runTool(args);
    QVERIFY2(ok, qPrintable(output));
    QVERIFY(output.contains("M dir/b.txt"));

    QVERIFY(!QFile::exists(gTempDir->filePath("a.txt")));
    QCOMPARE(readTextFile(gTempDir->filePath("dir/b.txt")), QString("new content\n"));
}

void LlamaToolsTest::tool_updateSameFileTwice()
{
    // Two Update sections for the same file must both take effect: the second
    // is applied on top of the first, not on the original content.
    writeTextFile(gTempDir->filePath("multi.txt"), "l1\nl2\nl3\n");

    const QString patchText = QStringLiteral(
        "*** Begin Patch\n"
        "*** Update File: multi.txt\n"
        "@@\n"
        "-l2\n"
        "+two\n"
        "*** Update File: multi.txt\n"
        "@@\n"
        "-l3\n"
        "+three\n"
        "*** End Patch");

    QJsonObject args;
    args[QStringLiteral("patchText")] = patchText;

    auto [output, ok] = runTool(args);
    QVERIFY2(ok, qPrintable(output));
    QCOMPARE(readTextFile(gTempDir->filePath("multi.txt")), QString("l1\ntwo\nthree\n"));
}

void LlamaToolsTest::tool_updateNoChanges()
{
    // An Update whose removed and added lines are identical must be rejected
    // instead of reporting a no-op "success".
    writeTextFile(gTempDir->filePath("noop.txt"), "one\ntwo\n");

    const QString patchText = QStringLiteral(
        "*** Begin Patch\n"
        "*** Update File: noop.txt\n"
        "@@\n"
        "-two\n"
        "+two\n"
        "*** End Patch");

    QJsonObject args;
    args[QStringLiteral("patchText")] = patchText;

    auto [output, ok] = runTool(args);
    QVERIFY(!ok);
    QVERIFY(output.contains("no changes made"));
    // The file must be left untouched.
    QCOMPARE(readTextFile(gTempDir->filePath("noop.txt")), QString("one\ntwo\n"));
}

void LlamaToolsTest::tool_emptyPatchText()
{
    QJsonObject args;
    auto [output, ok] = runTool(args);
    QVERIFY(!ok);
    QVERIFY(output.contains("patchText"));
}

void LlamaToolsTest::tool_invalidFormat()
{
    QJsonObject args;
    args["patchText"] = "this is not a patch";
    auto [output, ok] = runTool(args);
    QVERIFY(!ok);
    QVERIFY(output.contains("apply_patch verification failed"));
    QVERIFY(output.contains("missing Begin/End markers"));
}

void LlamaToolsTest::tool_emptyEnvelope()
{
    QJsonObject args;
    args["patchText"] = "*** Begin Patch\n*** End Patch";
    auto [output, ok] = runTool(args);
    QVERIFY(!ok);
    QVERIFY(output.contains("no hunks"));
}

void LlamaToolsTest::tool_updateMissingFile()
{
    const QString patchText = QStringLiteral(
        "*** Begin Patch\n"
        "*** Update File: does_not_exist.txt\n"
        "@@\n"
        "-x\n"
        "+y\n"
        "*** End Patch");

    QJsonObject args;
    args["patchText"] = patchText;
    auto [output, ok] = runTool(args);
    QVERIFY(!ok);
    QVERIFY(output.contains("was not found in the working directory"));
}

void LlamaToolsTest::tool_atomicFailure()
{
    // A valid Add followed by an Update of a missing file: nothing
    // may be written to disk.
    const QString patchText = QStringLiteral(
        "*** Begin Patch\n"
        "*** Add File: ok.txt\n"
        "+ok\n"
        "*** Update File: missing.txt\n"
        "@@\n"
        "-x\n"
        "+y\n"
        "*** End Patch");

    QJsonObject args;
    args["patchText"] = patchText;
    auto [output, ok] = runTool(args);
    QVERIFY(!ok);
    QVERIFY(output.contains("apply_patch verification failed"));
    QVERIFY(!QFile::exists(gTempDir->filePath("ok.txt")));
}

void LlamaToolsTest::tool_toolDefinition()
{
    ApplyPatchTool tool;
    const QString def = tool.toolDefinition();

    QVERIFY(def.contains("apply_patch"));
    QVERIFY(def.contains("patchText"));
    QVERIFY(def.contains("*** Begin Patch"));
    QVERIFY(def.contains("required"));
    QVERIFY(def.contains("Example"));

    QJsonParseError err;
    const QJsonDocument doc = QJsonDocument::fromJson(def.toUtf8(), &err);
    QCOMPARE(err.error, QJsonParseError::NoError);
    QVERIFY(doc.isObject());

    // The definition must be human-readable, i.e. formatted over multiple lines
    QVERIFY2(def.count(QLatin1Char('\n')) > 10, qPrintable(def));
}

void LlamaToolsTest::tool_oneLineSummary()
{
    ApplyPatchTool tool;

    QJsonObject add;
    add["patchText"] = QStringLiteral(
        "*** Begin Patch\n"
        "*** Add File: moonphase7/main.cpp\n"
        "+int main() { return 0; }\n"
        "*** End Patch");
    QCOMPARE(tool.oneLineSummary(add), QString("Add `moonphase7/main.cpp`"));

    QJsonObject single;
    single["patchText"] = QStringLiteral(
        "*** Begin Patch\n"
        "*** Update File: src/main.cpp\n"
        "@@\n"
        "-a\n"
        "+b\n"
        "*** End Patch");
    QCOMPARE(tool.oneLineSummary(single), QString("Edit `src/main.cpp`"));

    QJsonObject del;
    del["patchText"] = QStringLiteral(
        "*** Begin Patch\n"
        "*** Delete File: obsolete.txt\n"
        "*** End Patch");
    QCOMPARE(tool.oneLineSummary(del), QString("Delete `obsolete.txt`"));

    QJsonObject move;
    move["patchText"] = QStringLiteral(
        "*** Begin Patch\n"
        "*** Update File: a.txt\n"
        "*** Move to: dir/b.txt\n"
        "@@\n"
        "-a\n"
        "+b\n"
        "*** End Patch");
    QCOMPARE(tool.oneLineSummary(move), QString("Move `a.txt` to `dir/b.txt`"));

    QJsonObject multi;
    multi["patchText"] = QStringLiteral(
        "*** Begin Patch\n"
        "*** Add File: a.txt\n"
        "+x\n"
        "*** Delete File: b.txt\n"
        "*** End Patch");
    QCOMPARE(tool.oneLineSummary(multi), QString("Apply patch to 2 files"));

    QJsonObject invalid;
    invalid["patchText"] = "garbage";
    QCOMPARE(tool.oneLineSummary(invalid), QString("Apply patch"));
}

void LlamaToolsTest::tool_streamingSummary_empty()
{
    ApplyPatchTool tool;
    QCOMPARE(tool.streamingSummary(QString()), QString());

    // Only the envelope has arrived so far - no file section yet.
    QCOMPARE(tool.streamingSummary(QStringLiteral(
                 "{\"patchText\": \"*** Begin Patch\\n\"")),
             QString());
}

void LlamaToolsTest::tool_streamingSummary_addFile()
{
    ApplyPatchTool tool;
    // The raw argument JSON as it looks mid-stream: the patch text is
    // truncated inside the JSON string value, newlines are escaped.
    QCOMPARE(tool.streamingSummary(QStringLiteral(
                 "{\"patchText\": \"*** Begin Patch\\n"
                 "*** Add File: moonphase8/main.cpp\\n"
                 "+int main() {")),
             QString("Add `moonphase8/main.cpp`"));
}

void LlamaToolsTest::tool_streamingSummary_updateFile()
{
    ApplyPatchTool tool;
    QCOMPARE(tool.streamingSummary(QStringLiteral(
                 "{\"patchText\": \"*** Begin Patch\\n"
                 "*** Update File: src/app.py\\n"
                 "@@ def greet():\\n"
                 " def greet():\\n"
                 "-    print(")),
             QString("Edit `src/app.py`"));
}

void LlamaToolsTest::tool_streamingSummary_moveFile()
{
    ApplyPatchTool tool;
    QCOMPARE(tool.streamingSummary(QStringLiteral(
                 "{\"patchText\": \"*** Begin Patch\\n"
                 "*** Update File: old/name.txt\\n"
                 "*** Move to: new/name.txt\\n"
                 "@@\\n"
                 "-old content")),
             QString("Move `old/name.txt` to `new/name.txt`"));
}

void LlamaToolsTest::tool_streamingSummary_moveAfterHunkIgnored()
{
    // A "Move to" that appears after the first hunk is not a rename.
    ApplyPatchTool tool;
    QCOMPARE(tool.streamingSummary(QStringLiteral(
                 "{\"patchText\": \"*** Begin Patch\\n"
                 "*** Update File: a.txt\\n"
                 "@@\\n"
                 "-x\\n"
                 "*** Move to: b.txt")),
             QString("Edit `a.txt`"));
}

void LlamaToolsTest::tool_streamingSummary_deleteFile()
{
    ApplyPatchTool tool;
    QCOMPARE(tool.streamingSummary(QStringLiteral(
                 "{\"patchText\": \"*** Begin Patch\\n"
                 "*** Delete File: obsolete.txt")),
             QString("Delete `obsolete.txt`"));
}

void LlamaToolsTest::tool_streamingSummary_firstSectionWins()
{
    // Multiple files: the summary reflects the first file section.
    ApplyPatchTool tool;
    QCOMPARE(tool.streamingSummary(QStringLiteral(
                 "{\"patchText\": \"*** Begin Patch\\n"
                 "*** Add File: a.txt\\n"
                 "+x\\n"
                 "*** Update File: b.txt\\n"
                 "@@")),
             QString("Add `a.txt`"));
}

void LlamaToolsTest::tool_detailsMarkdown()
{
    ApplyPatchTool tool;

    // Created file: full content in a language-tagged code block, no diff
    QJsonObject addArgs;
    addArgs["patchText"] = QStringLiteral(
        "*** Begin Patch\n"
        "*** Add File: src/main.cpp\n"
        "+int main() { return 0; }\n"
        "*** End Patch");
    const QString addDetails
        = tool.detailsMarkdown(addArgs, QStringLiteral("Success. Updated the following files:\nA src/main.cpp"), true);
    // Single-file patch: no per-file header (the summary already says
    // "Add src/main.cpp").
    QVERIFY(!addDetails.contains("created"));
    QVERIFY(addDetails.startsWith("```cpp"));
    QVERIFY(addDetails.contains("int main() { return 0; }"));
    QVERIFY(!addDetails.contains("@@"));

    // Edited file: unified diff with line numbers in the @@ header
    writeTextFile(gTempDir->filePath("modify.txt"), "line1\nline2\n");
    QJsonObject editArgs;
    editArgs["patchText"] = QStringLiteral(
        "*** Begin Patch\n"
        "*** Update File: modify.txt\n"
        "@@\n"
        "-line2\n"
        "+changed\n"
        "*** End Patch");
    auto [output, ok] = runTool(editArgs);
    QVERIFY2(ok, qPrintable(output));
    const QString editDetails = tool.detailsMarkdown(editArgs, output, ok);
    QVERIFY(!editDetails.contains("edited"));
    QVERIFY(editDetails.contains("@@ -2,1 +2,1 @@"));
    QVERIFY(editDetails.contains("-line2"));
    QVERIFY(editDetails.contains("+changed"));
    QVERIFY(editDetails.startsWith("```diff"));

    // Multi-file patches keep per-file headers to tell the sections apart
    // (the summary only says "Apply patch to N files" there).
    QJsonObject multiArgs;
    multiArgs[QStringLiteral("patchText")] = QStringLiteral(
        "*** Begin Patch\n"
        "*** Add File: a.txt\n"
        "+one\n"
        "*** Delete File: b.txt\n"
        "*** End Patch");
    const QString multiDetails = tool.detailsMarkdown(multiArgs, QStringLiteral("Success"), true);
    QVERIFY(multiDetails.contains(QStringLiteral("created `a.txt`")));
    QVERIFY(multiDetails.contains(QStringLiteral("deleted `b.txt`")));

    // Failed patch: the error text is shown as-is (no error header; the X
    // icon in the summary marks the failure).
    QCOMPARE(tool.detailsMarkdown(addArgs, QStringLiteral("apply_patch verification failed: boom"), false),
             QStringLiteral("apply_patch verification failed: boom"));
}

// ============================================================================
// EditFileTool
// ============================================================================

void LlamaToolsTest::editfile_exact()
{
    QCOMPARE(applyEdits(QStringLiteral("alpha\nbeta\ngamma\n"),
                        {{QStringLiteral("beta"), QStringLiteral("B")}}),
              QString("alpha\nB\ngamma\n"));
}

void LlamaToolsTest::editfile_multipleEdits()
{
    // Both edits are matched against the original content.
    QCOMPARE(applyEdits(QStringLiteral("one\ntwo\nthree\nfour\n"),
                        {{QStringLiteral("one"), QStringLiteral("1")},
                         {QStringLiteral("four"), QStringLiteral("4")}}),
              QString("1\ntwo\nthree\n4\n"));
}

void LlamaToolsTest::editfile_multiline()
{
    QCOMPARE(applyEdits(QStringLiteral("int main()\n{\n    return 1;\n}\n"),
                        {{QStringLiteral("    return 1;"), QStringLiteral("    return 0;")}}),
              QString("int main()\n{\n    return 0;\n}\n"));
}

void LlamaToolsTest::editfile_uniqueError()
{
    const QString result = applyEdits(QStringLiteral("x\nx\n"), {{QStringLiteral("x"), QStringLiteral("y")}});
    QVERIFY(result.startsWith("<error:"));
    QVERIFY(result.contains("Found 2 occurrences"));
    QVERIFY(result.contains("replace_all"));
}

void LlamaToolsTest::editfile_replaceAll()
{
    QString newContent;
    int replacements = 0;
    const QString err = Tools::applyTextEdits(QStringLiteral("x\ny\nx\n"),
                                               {{QStringLiteral("x"), QStringLiteral("X")}},
                                               true,
                                               newContent,
                                               &replacements);
    QCOMPARE(err, QString());
    QCOMPARE(newContent, QString("X\ny\nX\n"));
    QCOMPARE(replacements, 2);
}

void LlamaToolsTest::editfile_notFound()
{
    const QString result = applyEdits(QStringLiteral("alpha\n"), {{QStringLiteral("beta"), QStringLiteral("B")}});
    QVERIFY(result.startsWith("<error:"));
    QVERIFY(result.contains("Could not find"));
}

void LlamaToolsTest::editfile_notFoundDiagnostic()
{
    // The first line matches but the second is wrong: the diagnostic should
    // point the model at the closest match.
    const QString result = applyEdits(
        QStringLiteral("foo bar\nbaz qux\n"),
        {{QStringLiteral("foo bar\nhello world"), QStringLiteral("changed")}});
    QVERIFY(result.startsWith("<error:"));
    QVERIFY(result.contains("Could not find"));
    QVERIFY(result.contains("Closest match"));
    QVERIFY(result.contains("1 of 2 lines matched"));
}

void LlamaToolsTest::editfile_noChange()
{
    const QString result = applyEdits(QStringLiteral("alpha\n"), {{QStringLiteral("alpha"), QStringLiteral("alpha")}});
    QVERIFY(result.startsWith("<error:"));
    QVERIFY(result.contains("identical"));
}

void LlamaToolsTest::editfile_emptyOldText()
{
    const QString result = applyEdits(QStringLiteral("alpha\n"), {{QString(), QStringLiteral("x")}});
    QVERIFY(result.startsWith("<error:"));
    QVERIFY(result.contains("must not be empty"));
}

void LlamaToolsTest::editfile_overlap()
{
    const QString result = applyEdits(QStringLiteral("a b c\n"),
                                      {{QStringLiteral("a b"), QStringLiteral("1")},
                                       {QStringLiteral("b c"), QStringLiteral("2")}});
    QVERIFY(result.startsWith("<error:"));
    QVERIFY(result.contains("overlap"));
}

void LlamaToolsTest::editfile_fuzzyUnicode()
{
    // The file uses a smart quote the model did not reproduce - the exact
    // match fails, the line-based fuzzy match succeeds, and the rest of the
    // file keeps its original bytes.
    const QString file = QStringLiteral("line1\nsay \u201Chello\u201D\nline3\n");
    QCOMPARE(applyEdits(file, {{QStringLiteral("say \"hello\""), QStringLiteral("say goodbye")}}),
              QString("line1\nsay goodbye\nline3\n"));
}

void LlamaToolsTest::editfile_fuzzyTrailingWhitespace()
{
    // The model's oldText has a trailing space, the file a trailing tab:
    // the exact match fails, the fuzzy (trailing-whitespace-insensitive)
    // line match succeeds and the whole line is replaced.
    const QString file = QStringLiteral("int a = 1;   \nint b = 2;\t\n");
    QCOMPARE(applyEdits(file, {{QStringLiteral("int b = 2; "), QStringLiteral("int b = 3;")}}),
              QString("int a = 1;   \nint b = 3;\n"));
}

void LlamaToolsTest::editfile_crlf()
{
    QCOMPARE(applyEdits(QStringLiteral("a\r\nb\r\nc\r\n"),
                        {{QStringLiteral("b"), QStringLiteral("B")}}),
              QString("a\r\nB\r\nc\r\n"));
}

void LlamaToolsTest::editfile_bom()
{
    QCOMPARE(applyEdits(QString(QChar(0xFEFF)) + QStringLiteral("a\nb\n"),
                        {{QStringLiteral("b"), QStringLiteral("B")}}),
              QString(QChar(0xFEFF)) + QString("a\nB\n"));
}

void LlamaToolsTest::editfile_missingFile()
{
    QJsonObject args;
    args[QStringLiteral("path")] = QStringLiteral("does_not_exist.txt");
    QJsonArray edits;
    QJsonObject edit;
    edit[QStringLiteral("oldText")] = QStringLiteral("x");
    edit[QStringLiteral("newText")] = QStringLiteral("y");
    edits.append(edit);
    args[QStringLiteral("edits")] = edits;

    auto [output, ok] = runTool<Tools::EditFileTool>(args);
    QVERIFY(!ok);
    QVERIFY(output.contains("was not found in the working directory"));
}

void LlamaToolsTest::editfile_emptyEdits()
{
    QJsonObject args;
    args[QStringLiteral("path")] = QStringLiteral("x.txt");
    args[QStringLiteral("edits")] = QJsonArray{};

    auto [output, ok] = runTool<Tools::EditFileTool>(args);
    QVERIFY(!ok);
    QVERIFY(output.contains("at least one replacement"));
}

void LlamaToolsTest::editfile_toolDefinition()
{
    Tools::EditFileTool tool;
    const QString def = tool.toolDefinition();

    QJsonParseError err;
    const QJsonDocument doc = QJsonDocument::fromJson(def.toUtf8(), &err);
    QCOMPARE(err.error, QJsonParseError::NoError);
    QCOMPARE(doc.object()["function"].toObject()["name"].toString(), QString("edit_file"));
}

void LlamaToolsTest::editfile_summaries()
{
    Tools::EditFileTool tool;

    QJsonObject args;
    args[QStringLiteral("path")] = QStringLiteral("src/main.cpp");
    QJsonArray edits;
    QJsonObject edit;
    edit[QStringLiteral("oldText")] = QStringLiteral("a");
    edit[QStringLiteral("newText")] = QStringLiteral("b");
    edits.append(edit);
    args[QStringLiteral("edits")] = edits;

    QCOMPARE(tool.oneLineSummary(args), QString("edit `src/main.cpp`"));
    QCOMPARE(tool.streamingSummary(QStringLiteral("{\"path\": \"src/main.cpp\"")),
              QString("edit `src/main.cpp`"));
    QCOMPARE(tool.streamingSummary(QStringLiteral("{}")), QString());

    // The details markdown is the result verbatim: on success it already
    // carries the unified diff, on failure the raw error.
    args[QStringLiteral("path")] = QStringLiteral("f.txt");
    const QString result = QStringLiteral("Successfully replaced 1 block(s) in f.txt.\n"
                                          "```diff\n@@ -1,1 +1,1 @@\n-a\n+b\n```");
    QCOMPARE(tool.detailsMarkdown(args, result, true), result);
    QCOMPARE(tool.detailsMarkdown(args, QStringLiteral("Could not find oldText"), false),
              QStringLiteral("Could not find oldText"));
}

// ============================================================================
// WriteTool
// ============================================================================

void LlamaToolsTest::write_relativePathInStartupProject()
{
    // A startup project in its own directory, distinct from the general
    // project directory (gTempDir).  A relative path to a new file must be
    // resolved against the project directory, not the general one.
    const Utils::FilePath projectDir = Utils::FilePath::fromString(gTempDir->filePath("myproject"));
    QVERIFY(projectDir.ensureWritableDir());
    ProjectExplorer::ProjectManager::setStartupProject(projectDir.toFSPathString());

    QJsonObject args;
    args[QStringLiteral("path")] = QStringLiteral("src/newfile.txt");
    args[QStringLiteral("content")] = QStringLiteral("in the project\n");

    auto [output, ok] = runTool<Tools::WriteTool>(args);
    QVERIFY2(ok, qPrintable(output));

    QCOMPARE(readTextFile(projectDir.pathAppended("src/newfile.txt").toFSPathString()),
             QString("in the project\n"));
    QVERIFY(!QFile::exists(gTempDir->filePath("src/newfile.txt")));

    ProjectExplorer::ProjectManager::resetStartupProject();
}

void LlamaToolsTest::write_newFile()
{
    QJsonObject args;
    args[QStringLiteral("path")] = QStringLiteral("hello.txt");
    args[QStringLiteral("content")] = QStringLiteral("world\n");

    auto [output, ok] = runTool<Tools::WriteTool>(args);
    QVERIFY2(ok, qPrintable(output));
    QVERIFY(output.startsWith("Successfully wrote"));
    QCOMPARE(readTextFile(gTempDir->filePath("hello.txt")), QString("world\n"));
}

void LlamaToolsTest::write_nestedDirs()
{
    QJsonObject args;
    args[QStringLiteral("path")] = QStringLiteral("a/b/c/deep.txt");
    args[QStringLiteral("content")] = QStringLiteral("deep\n");

    auto [output, ok] = runTool<Tools::WriteTool>(args);
    QVERIFY2(ok, qPrintable(output));
    QCOMPARE(readTextFile(gTempDir->filePath("a/b/c/deep.txt")), QString("deep\n"));
}

void LlamaToolsTest::write_overwrite()
{
    writeTextFile(gTempDir->filePath("old.txt"), QStringLiteral("old content\n"));

    QJsonObject args;
    args[QStringLiteral("path")] = QStringLiteral("old.txt");
    args[QStringLiteral("content")] = QStringLiteral("new content\n");

    auto [output, ok] = runTool<Tools::WriteTool>(args);
    QVERIFY2(ok, qPrintable(output));
    QCOMPARE(readTextFile(gTempDir->filePath("old.txt")), QString("new content\n"));
}

void LlamaToolsTest::write_missingPath()
{
    QJsonObject args;
    args[QStringLiteral("path")] = QString();
    args[QStringLiteral("content")] = QStringLiteral("x");

    auto [output, ok] = runTool<Tools::WriteTool>(args);
    QVERIFY(!ok);
    QVERIFY(output.contains("non-empty"));
}

void LlamaToolsTest::write_missingContent()
{
    QJsonObject args;
    args[QStringLiteral("path")] = QStringLiteral("nocontent.txt");

    auto [output, ok] = runTool<Tools::WriteTool>(args);
    QVERIFY(!ok);
    QVERIFY(output.contains("content"));
}

void LlamaToolsTest::write_parentIsFile()
{
    writeTextFile(gTempDir->filePath("plainfile"), QStringLiteral("not a dir\n"));

    QJsonObject args;
    args[QStringLiteral("path")] = QStringLiteral("plainfile/inner.txt");
    args[QStringLiteral("content")] = QStringLiteral("x\n");

    auto [output, ok] = runTool<Tools::WriteTool>(args);
    QVERIFY(!ok);
    QVERIFY(output.contains("parent path is a file"));
}

void LlamaToolsTest::write_toolDefinition()
{
    Tools::WriteTool tool;
    const QString def = tool.toolDefinition();

    QJsonParseError err;
    const QJsonDocument doc = QJsonDocument::fromJson(def.toUtf8(), &err);
    QCOMPARE(err.error, QJsonParseError::NoError);
    const QJsonObject fn = doc.object()[QStringLiteral("function")].toObject();
    QCOMPARE(fn[QStringLiteral("name")].toString(), QString("write"));
    const QJsonObject params = fn[QStringLiteral("parameters")].toObject();
    QCOMPARE(params[QStringLiteral("required")].toArray().size(), 2);
}

void LlamaToolsTest::write_summaries()
{
    Tools::WriteTool tool;

    QJsonObject args;
    args[QStringLiteral("path")] = QStringLiteral("src/main.cpp");
    args[QStringLiteral("content")] = QStringLiteral("int main() {}\n");

    QCOMPARE(tool.oneLineSummary(args), QString("write `src/main.cpp`"));
    QCOMPARE(tool.streamingSummary(QStringLiteral("{\"path\": \"src/main.cpp\"")),
              QString("write `src/main.cpp`"));
    QCOMPARE(tool.streamingSummary(QStringLiteral("{}")), QString());

    // On success the details markdown shows the written content as a code block.
    const QString md = tool.detailsMarkdown(args, QStringLiteral("Successfully wrote 16 bytes to src/main.cpp."), true);
    QVERIFY(md.contains("```"));
    QVERIFY(md.contains("int main() {}"));
    QVERIFY(!md.startsWith(QStringLiteral("**Error**")));

    // A failed run shows the error as-is (no error header; the X icon in
    // the summary marks the failure).
    QVERIFY(tool.detailsMarkdown(args, QStringLiteral("Cannot write \"src/main.cpp\": boom"), false)
                .startsWith(QStringLiteral("Cannot write")));
}

void LlamaToolsTest::write_sourceLocations()
{
    // A successful write points at the first line of the written file; a
    // failed one (or a missing path) points nowhere.
    QJsonObject args;
    args[QStringLiteral("path")] = QStringLiteral("written.txt");
    args[QStringLiteral("content")] = QStringLiteral("hello\n");
    auto [output, ok] = runTool<Tools::WriteTool>(args);
    QVERIFY2(ok, qPrintable(output));

    Tools::WriteTool tool;
    const QVector<SourceLocation> locs = tool.sourceLocations(args, output, ok);
    QCOMPARE(locs.size(), 1);
    QCOMPARE(locs.first().line, 1);
    QCOMPARE(locs.first().file, Utils::FilePath::fromString(gTempDir->path() + "/written.txt"));

    QVERIFY(tool.sourceLocations(args, QStringLiteral("error"), false).isEmpty());
    QVERIFY(tool.sourceLocations(QJsonObject{}, output, true).isEmpty());
}

// ============================================================================
// codeFence / summaryPreview / truncatedPreview
// ============================================================================

void LlamaToolsTest::codeFence_escaping()
{
    // Plain content gets a normal fence.
    QCOMPARE(codeFence(QStringLiteral("plain")), QString("```\nplain\n```"));

    // Content with triple backticks needs a longer fence, or it would close
    // the block early and the inner markdown would render live.
    QCOMPARE(codeFence(QStringLiteral("# T\n\n```cpp\ncode\n```")),
             QString("````\n# T\n\n```cpp\ncode\n```\n````"));
    QCOMPARE(codeFence(QStringLiteral("a ``` b"), QStringLiteral("json")),
             QString("````json\na ``` b\n````"));

    // Content with quadruple backticks needs five.
    QCOMPARE(codeFence(QStringLiteral("x ```` y")),
             QString("`````\nx ```` y\n`````"));

    // Empty content is fine.
    QCOMPARE(codeFence(QString()), QString("```\n\n```"));

    // Content that already ends with a newline (file content, command
    // output) must not gain a spurious empty last line in the fence body.
    QCOMPARE(codeFence(QStringLiteral("a\nb\n")), QString("```\na\nb\n```"));
    QCOMPARE(codeFence(QStringLiteral("a\nb\n\n")), QString("```\na\nb\n\n```"));
}

void LlamaToolsTest::codeSpan_escaping()
{
    // Plain text gets a single code span.
    QCOMPARE(codeSpan(QStringLiteral("src/main.cpp")),
             QString("`src/main.cpp`"));

    // Text containing a backtick needs a double backtick, or the inner
    // backtick would close the span early and render live markdown.
    QCOMPARE(codeSpan(QStringLiteral("a`b")), QString("`` a`b ``"));
    QCOMPARE(codeSpan(QStringLiteral("`")), QString("`` ` ``"));

    // The summaries of the file tools use the same escaping for paths.
    Tools::WriteTool writeTool;
    QJsonObject args;
    args[QStringLiteral("path")] = QStringLiteral("we`ird.txt");
    args[QStringLiteral("content")] = QStringLiteral("x");
    QCOMPARE(writeTool.oneLineSummary(args), QString("write `` we`ird.txt ``"));

    Tools::LsTool lsTool;
    QJsonObject lsArgs;
    lsArgs[QStringLiteral("path")] = QStringLiteral("we`ird");
    QCOMPARE(lsTool.oneLineSummary(lsArgs),
             QString("list directory `` we`ird ``"));
}

void LlamaToolsTest::write_markdownContent()
{
    // Writing a markdown file that contains code fences must not leak the
    // inner fences into the details view (they would render as live
    // markdown).
    const QString content = QStringLiteral("# Title\n\n```cpp\nint main() {}\n```\n");
    QJsonObject args;
    args[QStringLiteral("path")] = QStringLiteral("README.md");
    args[QStringLiteral("content")] = content;

    auto [output, ok] = runTool<Tools::WriteTool>(args);
    QVERIFY2(ok, qPrintable(output));

    Tools::WriteTool tool;
    const QString md = tool.detailsMarkdown(args, output, true);
    QVERIFY(md.contains(QStringLiteral("````markdown\n# Title")));
    QVERIFY(md.contains(QStringLiteral("```cpp\nint main() {}\n```")));
    // The outer fence is closed by a quadruple fence, not a triple one.
    QVERIFY(md.endsWith(QStringLiteral("````")));

    // The preview inherits the longer fence as well.
    const QString preview = tool.summaryPreview(args, output, true);
    QVERIFY(preview.contains(QStringLiteral("````")));
}

void LlamaToolsTest::tool_addMarkdownFile()
{
    // Same for apply_patch: a patch that adds a markdown file with code
    // blocks must fence the content with more than three backticks.
    QJsonObject args;
    args[QStringLiteral("patchText")] = QStringLiteral(
        "*** Begin Patch\n"
        "*** Add File: docs/notes.md\n"
        "+# Hello\n"
        "+```python\n"
        "+print(1)\n"
        "+```\n"
        "*** End Patch");

    auto [output, ok] = runTool(args);
    QVERIFY2(ok, qPrintable(output));

    ApplyPatchTool tool;
    const QString md = tool.detailsMarkdown(args, output, true);
    QVERIFY(md.contains(QStringLiteral("````markdown\n# Hello")));
    QVERIFY(md.contains(QStringLiteral("```python\nprint(1)\n```")));
    QVERIFY(md.endsWith(QStringLiteral("````")));
}

// ============================================================================
// summaryPreview / truncatedPreview
// ============================================================================

void LlamaToolsTest::preview_truncatedPreview()
{
    // Empty input stays empty.
    QCOMPARE(truncatedPreview(QString(), 3), QString());

    // Short text passes through untouched (no ellipsis).
    QCOMPARE(truncatedPreview(QStringLiteral("a\nb\nc"), 3), QString("a\nb\nc"));

    // Line overflow: cut to maxLines, an open fence is closed, no ellipsis
    // (the expand icon in the header signals more content).
    const QString longMd = QStringLiteral("```\nline1\nline2\nline3\nline4\nline5");
    QCOMPARE(truncatedPreview(longMd, 3), QString("```\nline1\nline2\n```"));

    // An already balanced fence is not double-closed.
    const QString balanced = QStringLiteral("```\nx\n```\nmore\neven more");
    QCOMPARE(truncatedPreview(balanced, 2), QString("```\nx\n```"));

    // Character overflow also truncates and keeps the fence closed.
    const QString wide = QStringLiteral("```\n") + QString(500, QLatin1Char('x'));
    const QString wideCut = truncatedPreview(wide, 10);
    QVERIFY(wideCut.size() <= previewCharLimit(10) + 10); // cut + fence close
    QVERIFY(wideCut.endsWith(QStringLiteral("\n```")));

    // Fenceless text is just cut.
    QCOMPARE(truncatedPreview(QStringLiteral("a\nb\nc\nd"), 2), QString("a\nb"));
}

void LlamaToolsTest::preview_defaultLineCount()
{
    // The default preview (a single fenced block) shows
    // toolPreviewLineCount() content lines: the opening fence line does not
    // eat a line of the budget.
    Tools::WriteTool tool;
    QJsonObject args;
    QString content;
    for (int i = 1; i <= 12; ++i)
        content += QStringLiteral("line%1\n").arg(i);
    content.chop(1);
    args[QStringLiteral("path")] = QStringLiteral("f.txt");
    args[QStringLiteral("content")] = content;

    const QString preview = tool.summaryPreview(args, QString(), true);
    QCOMPARE(preview,
             QStringLiteral("```text\nline1\nline2\nline3\nline4\nline5\nline6\nline7\nline8\n```"));
}

void LlamaToolsTest::preview_diagramFilesHaveNoPreview()
{
    // SVG and mermaid files render as a picture, so no text preview
    // (the full source is still available by expanding the tool call).
    const QString svg = QStringLiteral("<svg xmlns=\"http://www.w3.org/2000/svg\">\n"
                                       "  <rect width=\"10\" height=\"10\"/>\n"
                                       "</svg>");
    const QString mmd = QStringLiteral("flowchart LR\n  A[Start] --> B[End]");

    Tools::WriteTool writeTool;
    for (const QString &path : {QStringLiteral("icon.svg"), QStringLiteral("diagram.mmd")}) {
        QJsonObject args;
        args[QStringLiteral("path")] = path;
        args[QStringLiteral("content")]
            = path.endsWith(QStringLiteral(".svg")) ? svg : mmd;
        QCOMPARE(writeTool.summaryPreview(args, QString(), true), QString());
        // The failure case keeps the default behaviour (no preview: the X
        // icon marks the failed call).
        QCOMPARE(writeTool.summaryPreview(args, QStringLiteral("boom"), false), QString());
    }

    ApplyPatchTool patchTool;
    QJsonObject args;
    args[QStringLiteral("patchText")] = QStringLiteral(
        "*** Begin Patch\n"
        "*** Add File: icon.svg\n"
        "+<svg xmlns=\"http://www.w3.org/2000/svg\">\n"
        "+  <rect width=\"10\" height=\"10\"/>\n"
        "+</svg>\n"
        "*** End Patch");
    QCOMPARE(patchTool.summaryPreview(args, QString(), true), QString());

    // A patch that only edits (not adds) a diagram file keeps the diff
    // preview: the diff is the interesting part.
    QJsonObject editArgs;
    editArgs[QStringLiteral("patchText")] = QStringLiteral(
        "*** Begin Patch\n"
        "*** Update File: icon.svg\n"
        "@@\n"
        " <svg xmlns=\"http://www.w3.org/2000/svg\">\n"
        "-  <rect width=\"10\" height=\"10\"/>\n"
        "+  <rect width=\"20\" height=\"20\"/>\n"
        " </svg>\n"
        "*** End Patch");
    const QString editPreview = patchTool.summaryPreview(editArgs, QString(), true);
    // The diff of the edit is shown (the preview is not suppressed for
    // non-add hunks of diagram files); the changed line keeps its +/- prefix.
    QVERIFY2(editPreview.contains(QStringLiteral("-  <rect width=\"10\"")),
             qPrintable(editPreview));

    // A mixed patch (a diagram plus a regular file) keeps the preview: the
    // regular file's content is still worth showing.
    QJsonObject mixedArgs;
    mixedArgs[QStringLiteral("patchText")] = QStringLiteral(
        "*** Begin Patch\n"
        "*** Add File: icon.svg\n"
        "+<svg xmlns=\"http://www.w3.org/2000/svg\">\n"
        "+</svg>\n"
        "*** Add File: notes.txt\n"
        "+hello\n"
        "*** End Patch");
    QVERIFY2(!patchTool.summaryPreview(mixedArgs, QString(), true).isEmpty(),
             "a mixed patch keeps the preview of its non-diagram files");
}

void LlamaToolsTest::preview_bashTail()
{
    Tools::BashTool tool;

    // Long output: the *tail* is shown, prefixed with an ellipsis line. The
    // line count comes from the "Tool preview lines" setting (8 by default);
    // the ... marker line is on top of the content lines.
    QString output;
    for (int i = 1; i <= 10; ++i)
        output += QStringLiteral("l%1\n").arg(i);
    output.chop(1);
    const QString preview = tool.summaryPreview(QJsonObject(), output, true);
    QCOMPARE(preview,
             QString("```terminal\n...\nl3\nl4\nl5\nl6\nl7\nl8\nl9\nl10\n```"));
    QVERIFY(!preview.contains("l1\n"));

    // The setting is honoured: with 3 lines the compact tail is shown.
    const int oldLines = settings().toolPreviewLines();
    settings().toolPreviewLines.setValue(3);
    const QString compact = tool.summaryPreview(QJsonObject(), output, true);
    QCOMPARE(compact, QString("```terminal\n...\nl8\nl9\nl10\n```"));
    settings().toolPreviewLines.setValue(oldLines);

    // Short output passes through, still fenced.
    const QString shortPreview = tool.summaryPreview(QJsonObject(), QStringLiteral("ok"), true);
    QCOMPARE(shortPreview, QString("```terminal\nok\n```"));

    // Empty output: no preview.
    QCOMPARE(tool.summaryPreview(QJsonObject(), QString(), true), QString());
}

void LlamaToolsTest::preview_bashShort()
{
    // A single long line is character-capped (120 characters per line).
    Tools::BashTool tool;
    const QString preview = tool.summaryPreview(QJsonObject(), QString(2000, QLatin1Char('y')), true);
    QVERIFY(preview.size() <= previewCharLimit(8) + 16); // cap + fence overhead
    // The fence stays clean; no trailing ellipsis.
    QVERIFY(preview.endsWith(QStringLiteral("\n```")));
}

void LlamaToolsTest::preview_editDiff()
{
    Tools::EditFileTool tool;

    QJsonObject args;
    args[QStringLiteral("path")] = QStringLiteral("f.txt");
    QJsonArray edits;
    QJsonObject edit;
    edit[QStringLiteral("oldText")] = QStringLiteral("a");
    edit[QStringLiteral("newText")] = QStringLiteral("b");
    edits.append(edit);
    args[QStringLiteral("edits")] = edits;

    // The preview is derived from the result, which carries the unified diff.
    const QString preview = tool.summaryPreview(
        args,
        QStringLiteral("Successfully replaced 1 block(s) in f.txt.\n"
                       "```diff\n@@ -1,1 +1,1 @@\n-a\n+b\n```"),
        true);
    // The diff lines make it into the summary preview.
    QVERIFY(preview.contains("-a"));
    QVERIFY(preview.contains("+b"));
    QVERIFY(preview.contains("```diff"));
}

void LlamaToolsTest::preview_todoBase()
{
    // The collapsed summary previews the checklist with a sliding window of
    // toolPreviewLineCount() around the in_progress task.
    Tools::TodoWriteTool tool;

    // The fixtures below are sized for a 3-item window.
    const int oldLines = settings().toolPreviewLines();
    settings().toolPreviewLines.setValue(3);

    QJsonObject args;
    QJsonArray todos;
    for (int i = 0; i < 5; ++i) {
        QJsonObject t;
        t[QStringLiteral("content")] = QStringLiteral("task %1").arg(i);
        t[QStringLiteral("status")] = QStringLiteral("pending");
        todos.append(t);
    }
    args[QStringLiteral("todos")] = todos;

    const QString preview = tool.summaryPreview(args, QStringLiteral("Task list updated: 0 of 5 completed."), true);
    QVERIFY(preview.contains("- [ ] task 0"));
    QVERIFY(!preview.contains("task 4")); // outside the 3-item window
    QVERIFY(preview.endsWith(QStringLiteral("- [ ] task 2")));

    settings().toolPreviewLines.setValue(oldLines);
}

// ============================================================================
// TodoWriteTool
// ============================================================================

void LlamaToolsTest::todowrite_ok()
{
    Tools::TodoWriteTool todo;

    QJsonObject args;
    QJsonArray todos;
    QJsonObject t1;
    t1[QStringLiteral("content")] = QStringLiteral("Plan the work");
    t1[QStringLiteral("status")] = QStringLiteral("completed");
    QJsonObject t2;
    t2[QStringLiteral("content")] = QStringLiteral("Implement it");
    t2[QStringLiteral("status")] = QStringLiteral("in_progress");
    QJsonObject t3;
    t3[QStringLiteral("content")] = QStringLiteral("Test it");
    t3[QStringLiteral("status")] = QStringLiteral("pending");
    todos.append(t1);
    todos.append(t2);
    todos.append(t3);
    args[QStringLiteral("todos")] = todos;

    auto [output, ok] = runTool<Tools::TodoWriteTool>(args);
    QVERIFY2(ok, qPrintable(output));
    QVERIFY(output.contains("1 of 3 completed"));

    const QString md = todo.detailsMarkdown(args, output, ok);
    QVERIFY(md.contains("- [x] Plan the work"));
    QVERIFY(md.contains("- [ ] Implement it")); // in_progress renders as an unchecked box
    QVERIFY(md.contains("- [ ] Test it"));
}

void LlamaToolsTest::todowrite_slidingWindow()
{
    Tools::TodoWriteTool todo;

    // The fixtures below are sized for a 3-item window.
    const int oldLines = settings().toolPreviewLines();
    settings().toolPreviewLines.setValue(3);

    auto makeArgs = [](const QStringList &statuses) {
        QJsonObject args;
        QJsonArray todos;
        for (int i = 0; i < statuses.size(); ++i) {
            QJsonObject t;
            t[QStringLiteral("content")] = QStringLiteral("task%1").arg(i + 1);
            t[QStringLiteral("status")] = statuses.at(i);
            todos.append(t);
        }
        args[QStringLiteral("todos")] = todos;
        return args;
    };

    // The collapsed summary shows only the 3-item window; the expanded
    // details always show the complete list.
    auto check = [&](const QStringList &statuses,
                     const QStringList &inWindow,
                     const QStringList &notInWindow) {
        const QJsonObject args = makeArgs(statuses);

        const QString preview = todo.summaryPreview(args, QString(), true);
        for (const QString &s : inWindow)
            QVERIFY(preview.contains(s));
        for (const QString &s : notInWindow)
            QVERIFY(!preview.contains(s));

        const QString md = todo.detailsMarkdown(args, QString(), true);
        for (int i = 0; i < statuses.size(); ++i) {
            // The full marker (not just the task name), so "task1" can never
            // match "task10" if the fixtures grow to 10+ tasks.
            const QString marker =
                    (statuses.at(i) == QStringLiteral("completed")
                             ? QStringLiteral("- [x] task%1")
                             : QStringLiteral("- [ ] task%1"))
                            .arg(i + 1);
            QVERIFY(md.contains(marker));
        }
    };

    // in_progress in the middle: the window is centred on it.
    check({QStringLiteral("completed"),
           QStringLiteral("completed"),
           QStringLiteral("in_progress"),
           QStringLiteral("pending"),
           QStringLiteral("pending")},
          {QStringLiteral("- [x] task2"),
           QStringLiteral("- [ ] task3"),
           QStringLiteral("- [ ] task4")},
          {QStringLiteral("task1"), QStringLiteral("task5")});

    // in_progress at the start: the first 3.
    check({QStringLiteral("in_progress"),
           QStringLiteral("pending"),
           QStringLiteral("pending"),
           QStringLiteral("pending"),
           QStringLiteral("pending")},
          {QStringLiteral("- [ ] task1"),
           QStringLiteral("- [ ] task2"),
           QStringLiteral("- [ ] task3")},
          {QStringLiteral("task4"), QStringLiteral("task5")});

    // in_progress at the end: the last 3.
    check({QStringLiteral("completed"),
           QStringLiteral("completed"),
           QStringLiteral("completed"),
           QStringLiteral("completed"),
           QStringLiteral("in_progress")},
          {QStringLiteral("- [x] task3"),
           QStringLiteral("- [x] task4"),
           QStringLiteral("- [ ] task5")},
          {QStringLiteral("task1"), QStringLiteral("task2")});

    // all done: the last 3.
    check({QStringLiteral("completed"),
           QStringLiteral("completed"),
           QStringLiteral("completed"),
           QStringLiteral("completed"),
           QStringLiteral("completed")},
          {QStringLiteral("- [x] task3"),
           QStringLiteral("- [x] task4"),
           QStringLiteral("- [x] task5")},
          {QStringLiteral("task1"), QStringLiteral("task2")});

    // some done, none in progress: the first 3 (the completed head).
    check({QStringLiteral("completed"),
           QStringLiteral("completed"),
           QStringLiteral("pending"),
           QStringLiteral("pending"),
           QStringLiteral("pending")},
          {QStringLiteral("- [x] task1"),
           QStringLiteral("- [x] task2"),
           QStringLiteral("- [ ] task3")},
          {QStringLiteral("task4"), QStringLiteral("task5")});

    // 4 or fewer tasks: always the whole list (a 3-item window would hide a
    // single item, which reads as a missing task).
    check({QStringLiteral("in_progress"),
           QStringLiteral("pending"),
           QStringLiteral("pending"),
           QStringLiteral("pending")},
          {QStringLiteral("- [ ] task1"),
           QStringLiteral("- [ ] task2"),
           QStringLiteral("- [ ] task3"),
           QStringLiteral("- [ ] task4")},
          {});

    // 3 or fewer tasks: always the whole list.
    check({QStringLiteral("in_progress"),
           QStringLiteral("pending"),
           QStringLiteral("pending")},
          {QStringLiteral("- [ ] task1"),
           QStringLiteral("- [ ] task2"),
           QStringLiteral("- [ ] task3")},
          {});

    settings().toolPreviewLines.setValue(oldLines);
}

void LlamaToolsTest::todowrite_emptyList()
{
    QJsonObject args;
    args[QStringLiteral("todos")] = QJsonArray{};

    auto [output, ok] = runTool<Tools::TodoWriteTool>(args);
    QVERIFY(!ok);
    QVERIFY(output.contains("at least one task"));
}

void LlamaToolsTest::todowrite_emptyContent()
{
    QJsonObject args;
    QJsonArray todos;
    QJsonObject t;
    t[QStringLiteral("content")] = QStringLiteral("  ");
    t[QStringLiteral("status")] = QStringLiteral("pending");
    todos.append(t);
    args[QStringLiteral("todos")] = todos;

    auto [output, ok] = runTool<Tools::TodoWriteTool>(args);
    QVERIFY(!ok);
    QVERIFY(output.contains("empty"));
}

void LlamaToolsTest::todowrite_unknownStatus()
{
    QJsonObject args;
    QJsonArray todos;
    QJsonObject t;
    t[QStringLiteral("content")] = QStringLiteral("x");
    t[QStringLiteral("status")] = QStringLiteral("done");
    todos.append(t);
    args[QStringLiteral("todos")] = todos;

    auto [output, ok] = runTool<Tools::TodoWriteTool>(args);
    QVERIFY(!ok);
    QVERIFY(output.contains("unknown status"));

    // A failed run shows the error text, not the rejected list.
    Tools::TodoWriteTool tool;
    QCOMPARE(tool.detailsMarkdown(args, output, false), output);
}

void LlamaToolsTest::todowrite_twoInProgress()
{
    QJsonObject args;
    QJsonArray todos;
    for (int i = 0; i < 2; ++i) {
        QJsonObject t;
        t[QStringLiteral("content")] = QStringLiteral("task %1").arg(i);
        t[QStringLiteral("status")] = QStringLiteral("in_progress");
        todos.append(t);
    }
    args[QStringLiteral("todos")] = todos;

    auto [output, ok] = runTool<Tools::TodoWriteTool>(args);
    QVERIFY(!ok);
    QVERIFY(output.contains("only one task"));
}

void LlamaToolsTest::todowrite_toolDefinition()
{
    Tools::TodoWriteTool tool;
    const QString def = tool.toolDefinition();

    QJsonParseError err;
    const QJsonDocument doc = QJsonDocument::fromJson(def.toUtf8(), &err);
    QCOMPARE(err.error, QJsonParseError::NoError);
    const QJsonObject fn = doc.object()[QStringLiteral("function")].toObject();
    QCOMPARE(fn[QStringLiteral("name")].toString(), QString("todo_write"));
}

void LlamaToolsTest::todowrite_summaries()
{
    Tools::TodoWriteTool tool;

    QJsonObject args;
    QJsonArray todos;
    QJsonObject t1;
    t1[QStringLiteral("content")] = QStringLiteral("a");
    t1[QStringLiteral("status")] = QStringLiteral("pending");
    QJsonObject t2;
    t2[QStringLiteral("content")] = QStringLiteral("b");
    t2[QStringLiteral("status")] = QStringLiteral("pending");
    todos.append(t1);
    todos.append(t2);
    args[QStringLiteral("todos")] = todos;

    QCOMPARE(tool.oneLineSummary(args), QString("update task list (2 tasks)"));
    QCOMPARE(tool.streamingSummary(QStringLiteral("{\"todos\": []")),
              QString("update task list"));
}

// ============================================================================
// WebFetchTool
// ============================================================================

void LlamaToolsTest::webfetch_normalizeUrl()
{
    QCOMPARE(Tools::normalizeFetchUrl(QStringLiteral(" https://doc.qt.io/qt-6/ ")),
             QString("https://doc.qt.io/qt-6/"));
    QCOMPARE(Tools::normalizeFetchUrl(QStringLiteral("http://localhost:9931/api")),
              QString("http://localhost:9931/api"));
    QVERIFY(Tools::normalizeFetchUrl(QStringLiteral("doc.qt.io/qt-6/")).isEmpty());
    QVERIFY(Tools::normalizeFetchUrl(QStringLiteral("ftp://example.com/x")).isEmpty());
    QVERIFY(Tools::normalizeFetchUrl(QString()).isEmpty());
}

void LlamaToolsTest::webfetch_htmlToMarkdown()
{
    const QString html = QStringLiteral(
        "<!DOCTYPE html><html><head><title>Ignored</title>"
        "<script>var x = 1;</script><style>body { color: red }</style></head><body>"
        "<h1>Title Here</h1>"
        "<p>Some <a href=\"https://example.com/page\">link</a>, "
        "<code>inline code</code> and <b>bold</b> text.</p>"
        "<ul><li>first item</li><li>second item</li></ul>"
        "<pre><code>int x = 1;\nint y = 2;</code></pre>"
        "</body></html>");

    const QString md = Tools::htmlToMarkdown(html);
    QVERIFY2(md.contains(QStringLiteral("# Title Here")), qPrintable(md));
    QVERIFY2(md.contains(QStringLiteral("[link](https://example.com/page)")), qPrintable(md));
    QVERIFY2(md.contains(QStringLiteral("`inline code`")), qPrintable(md));
    QVERIFY2(md.contains(QStringLiteral("**bold**")), qPrintable(md));
    QVERIFY2(md.contains(QStringLiteral("- first item")), qPrintable(md));
    QVERIFY2(md.contains(QStringLiteral("- second item")), qPrintable(md));
    QVERIFY2(md.contains(QStringLiteral("```\nint x = 1;\nint y = 2;\n```")), qPrintable(md));

    // Boilerplate must be stripped
    QVERIFY(!md.contains("var x = 1"));
    QVERIFY(!md.contains("color: red"));
    QVERIFY(!md.contains("Ignored"));
}

void LlamaToolsTest::webfetch_htmlToText()
{
    const QString html = QStringLiteral(
        "<html><head><script>secret()</script></head>"
        "<body><h2>Heading</h2><p>Visible <b>text</b> here.</p></body></html>");

    const QString text = Tools::htmlToText(html);
    QVERIFY2(text.contains("Heading"), qPrintable(text));
    QVERIFY2(text.contains("Visible text here."), qPrintable(text));
    QVERIFY(!text.contains("secret()"));
}

void LlamaToolsTest::webfetch_toolDefinition()
{
    Tools::WebFetchTool tool;
    const QString def = tool.toolDefinition();

    QJsonParseError err;
    const QJsonDocument doc = QJsonDocument::fromJson(def.toUtf8(), &err);
    QCOMPARE(err.error, QJsonParseError::NoError);
    QCOMPARE(doc.object()["function"].toObject()["name"].toString(), QString("webfetch"));
    QVERIFY(def.contains("markdown"));
    QVERIFY(def.contains("required"));
}

void LlamaToolsTest::webfetch_summaries()
{
    Tools::WebFetchTool tool;

    QJsonObject args;
    args["url"] = "https://doc.qt.io/qt-6/";
    QCOMPARE(tool.oneLineSummary(args), QString("fetch https://doc.qt.io/qt-6/"));

    // Partial argument JSON, still streaming in
    QCOMPARE(tool.streamingSummary(QStringLiteral(
                 "{\"url\": \"https://doc.qt.io/qt-6")),
             QString("fetch https://doc.qt.io/qt-6"));
    QCOMPARE(tool.streamingSummary(QStringLiteral("{\"url\": \"")), QString());
    QCOMPARE(tool.streamingSummary(QStringLiteral("{}")), QString());
}

// ============================================================================
// WebSearchTool
// ============================================================================

void LlamaToolsTest::websearch_parseBraveResults()
{
    // Fixture mirroring the real api.search.brave.com response structure
    const QString json = QStringLiteral(
        "{\"type\":\"application/json\",\"web\":{\"results\":["
        "{\"title\":\"Qt 6 Reference Docs\","
        "\"url\":\"https://doc.qt.io/qt-6/index.html\","
        "\"description\":\"Official documentation for Qt 6.\"},"
        "{\"title\":\"Second\",\"url\":\"https://example.org/second\"},"
        "{\"title\":\"Dropped\"}]},\"takeaways\":{\"results\":[]}}");

    QJsonParseError err;
    const QJsonDocument doc = QJsonDocument::fromJson(json.toUtf8(), &err);
    QCOMPARE(err.error, QJsonParseError::NoError);

    const auto results = Tools::parseBraveResults(doc.object());
    QCOMPARE(results.size(), 2);
    QCOMPARE(results[0].title, QString("Qt 6 Reference Docs"));
    QCOMPARE(results[0].url, QString("https://doc.qt.io/qt-6/index.html"));
    QCOMPARE(results[0].snippet, QString("Official documentation for Qt 6."));

    // A result without a description gets an empty snippet
    QCOMPARE(results[1].title, QString("Second"));
    QCOMPARE(results[1].url, QString("https://example.org/second"));
    QVERIFY(results[1].snippet.isEmpty());

    QVERIFY(Tools::parseBraveResults(QJsonObject()).isEmpty());
}

void LlamaToolsTest::websearch_parseTavilyResults()
{
    // Fixture mirroring the real api.tavily.com response structure
    const QString json = QStringLiteral(
        "{\"query\":\"qt 6\",\"results\":["
        "{\"title\":\"Qt 6 Reference Docs\","
        "\"url\":\"https://doc.qt.io/qt-6/index.html\","
        "\"content\":\"Official documentation for Qt 6.\"},"
        "{\"title\":\"Second\",\"url\":\"https://example.org/second\"},"
        "{\"title\":\"Dropped\"}],\"answer\":null}");

    QJsonParseError err;
    const QJsonDocument doc = QJsonDocument::fromJson(json.toUtf8(), &err);
    QCOMPARE(err.error, QJsonParseError::NoError);

    const auto results = Tools::parseTavilyResults(doc.object());
    QCOMPARE(results.size(), 2);
    QCOMPARE(results[0].title, QString("Qt 6 Reference Docs"));
    QCOMPARE(results[0].url, QString("https://doc.qt.io/qt-6/index.html"));
    QCOMPARE(results[0].snippet, QString("Official documentation for Qt 6."));

    // A result without content gets an empty snippet
    QCOMPARE(results[1].title, QString("Second"));
    QCOMPARE(results[1].url, QString("https://example.org/second"));
    QVERIFY(results[1].snippet.isEmpty());

    QVERIFY(Tools::parseTavilyResults(QJsonObject()).isEmpty());
}

void LlamaToolsTest::websearch_parseSearxngResults()
{
    // Fixture mirroring a SearXNG search?format=json response
    const QString json = QStringLiteral(
        "{\"query\":\"qt 6\",\"number_of_results\":2,\"results\":["
        "{\"title\":\"Qt 6 Reference Docs\","
        "\"url\":\"https://doc.qt.io/qt-6/index.html\","
        "\"content\":\"Official documentation for Qt 6.\","
        "\"engine\":\"google\"},"
        "{\"title\":\"Second\",\"url\":\"https://example.org/second\"},"
        "{\"title\":\"Dropped\"}],\"answers\":null}");

    QJsonParseError err;
    const QJsonDocument doc = QJsonDocument::fromJson(json.toUtf8(), &err);
    QCOMPARE(err.error, QJsonParseError::NoError);

    const auto results = Tools::parseSearxngResults(doc.object());
    QCOMPARE(results.size(), 2);
    QCOMPARE(results[0].title, QString("Qt 6 Reference Docs"));
    QCOMPARE(results[0].url, QString("https://doc.qt.io/qt-6/index.html"));
    QCOMPARE(results[0].snippet, QString("Official documentation for Qt 6."));

    // A result without content gets an empty snippet
    QCOMPARE(results[1].title, QString("Second"));
    QCOMPARE(results[1].url, QString("https://example.org/second"));
    QVERIFY(results[1].snippet.isEmpty());

    QVERIFY(Tools::parseSearxngResults(QJsonObject()).isEmpty());
}

void LlamaToolsTest::websearch_searxngSearchUrl()
{
    // The "/search" path is appended to the instance's base URL, with or
    // without a trailing slash.
    QCOMPARE(Tools::searxngSearchUrl(QStringLiteral("http://localhost:8080")),
             QString("http://localhost:8080/search"));
    QCOMPARE(Tools::searxngSearchUrl(QStringLiteral("http://localhost:8080/")),
             QString("http://localhost:8080/search"));
    // A URL that already points at the search endpoint is left alone.
    QCOMPARE(Tools::searxngSearchUrl(QStringLiteral("http://localhost:8080/search")),
             QString("http://localhost:8080/search"));
    // ...with or without a trailing slash (no doubled path).
    QCOMPARE(Tools::searxngSearchUrl(QStringLiteral("http://localhost:8080/search/")),
             QString("http://localhost:8080/search"));
    // A path prefix (reverse-proxy setups) is preserved.
    QCOMPARE(Tools::searxngSearchUrl(QStringLiteral("https://example.org/searxng/")),
             QString("https://example.org/searxng/search"));
}

void LlamaToolsTest::websearch_isConfigured()
{
    using Config = Tools::WebSearchConfig;

    // DuckDuckGo: keyless, always configured.
    Config c;
    c.provider = QStringLiteral("duckduckgo");
    QVERIFY(c.isConfigured());

    // Exa: hosted endpoint needs a key.
    c = Config{};
    c.provider = QStringLiteral("exa");
    QVERIFY(!c.isConfigured());
    c.exaApiKey = QStringLiteral("secret");
    QVERIFY(c.isConfigured());

    // Exa: the settings aspect pre-fills the hosted URL as default - that
    // must not count as a configured custom endpoint (regression: the tool
    // would be advertised to every keyless user).
    c.exaApiKey.clear();
    c.exaUrl = QStringLiteral("https://mcp.exa.ai/mcp");
    QVERIFY(!c.isConfigured());

    // Exa: a *custom* endpoint (e.g. local proxy) works keyless.
    c.exaUrl = QStringLiteral("http://127.0.0.1:9931/mcp");
    QVERIFY(c.isConfigured());

    // Google: needs both key and cx.
    c = Config{};
    c.provider = QStringLiteral("google");
    QVERIFY(!c.isConfigured());
    c.googleApiKey = QStringLiteral("secret");
    QVERIFY(!c.isConfigured());
    c.googleCx = QStringLiteral("123");
    QVERIFY(c.isConfigured());

    // Brave / Tavily: key only.
    c = Config{};
    c.provider = QStringLiteral("brave");
    QVERIFY(!c.isConfigured());
    c.braveApiKey = QStringLiteral("secret");
    QVERIFY(c.isConfigured());

    c = Config{};
    c.provider = QStringLiteral("tavily");
    QVERIFY(!c.isConfigured());
    c.tavilyApiKey = QStringLiteral("secret");
    QVERIFY(c.isConfigured());

    // SearXNG: instance URL only, no key.
    c = Config{};
    c.provider = QStringLiteral("searxng");
    QVERIFY(!c.isConfigured());
    c.searxngUrl = QStringLiteral("http://localhost:8080");
    QVERIFY(c.isConfigured());
}

void LlamaToolsTest::websearch_toolDefinition()
{
    Tools::WebSearchTool tool;
    const QString def = tool.toolDefinition();

    QJsonParseError err;
    const QJsonDocument doc = QJsonDocument::fromJson(def.toUtf8(), &err);
    QCOMPARE(err.error, QJsonParseError::NoError);
    QCOMPARE(doc.object()["function"].toObject()["name"].toString(), QString("websearch"));
}

void LlamaToolsTest::websearch_summaries()
{
    Tools::WebSearchTool tool;

    QJsonObject args;
    args["query"] = "qt webengine offline";
    QCOMPARE(tool.oneLineSummary(args), QString("search qt webengine offline"));

    QCOMPARE(tool.streamingSummary(QStringLiteral(
                  "{\"query\": \"qt webengine")),
              QString("search qt webengine"));
    QCOMPARE(tool.streamingSummary(QStringLiteral("{\"query\": \"")), QString());
}

void LlamaToolsTest::websearch_exaEndpointUrl()
{
    // Without a key the endpoint is used as-is
    QCOMPARE(Tools::exaEndpointUrl(QStringLiteral("https://mcp.exa.ai/mcp"), QString()),
              QString("https://mcp.exa.ai/mcp"));

    // With a key it is appended as a query parameter
    QCOMPARE(Tools::exaEndpointUrl(QStringLiteral("https://mcp.exa.ai/mcp"),
                                   QStringLiteral("secret-key")),
              QString("https://mcp.exa.ai/mcp?exaApiKey=secret-key"));

    // Pre-existing query parameters are preserved
    QCOMPARE(Tools::exaEndpointUrl(QStringLiteral("https://mcp.exa.ai/mcp?x=1"),
                                   QStringLiteral("k2")),
              QString("https://mcp.exa.ai/mcp?x=1&exaApiKey=k2"));

    QVERIFY(Tools::exaEndpointUrl(QString(), QStringLiteral("k")).isEmpty());
}

void LlamaToolsTest::websearch_parseMcpResponse()
{
    // Plain JSON body
    const QString json = QStringLiteral(
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":{\"content\":"
        "[{\"type\":\"text\",\"text\":\"Title: A\\nURL: https://a.example\"}]}}");
    QCOMPARE(Tools::parseMcpSearchResponse(json),
              QString("Title: A\nURL: https://a.example"));

    // A non-text content item is skipped
    const QString mixed = QStringLiteral(
        "{\"result\":{\"content\":[{\"type\":\"image\"},{\"type\":\"text\",\"text\":\"hello\"}]}}");
    QCOMPARE(Tools::parseMcpSearchResponse(mixed), QString("hello"));

    // Garbage yields an empty string
    QCOMPARE(Tools::parseMcpSearchResponse(QStringLiteral("not json")), QString());
    QCOMPARE(Tools::parseMcpSearchResponse(QStringLiteral("{\"result\":{}}")), QString());
    QCOMPARE(Tools::parseMcpSearchResponse(QString()), QString());
}

void LlamaToolsTest::websearch_parseMcpResponseSse()
{
    // Server-sent-events body, as returned by mcp.exa.ai
    const QString sse = QStringLiteral(
        "event: message\n"
        "data: {\"result\":{\"content\":["
        "{\"type\":\"text\",\"text\":\"Title: B\\nURL: https://b.example\"}]}}\n"
        "\n");
    QCOMPARE(Tools::parseMcpSearchResponse(sse),
              QString("Title: B\nURL: https://b.example"));

    // A leading non-JSON data line is skipped
    const QString sseSkipped = QStringLiteral(
        "data: [NOTICE] synthetic\n"
        "data: {\"result\":{\"content\":[{\"type\":\"text\",\"text\":\"ok\"}]}}\n");
    QCOMPARE(Tools::parseMcpSearchResponse(sseSkipped), QString("ok"));
}

void LlamaToolsTest::websearch_parseGoogleResults()
{
    QJsonObject response;
    QJsonArray items;
    QJsonObject first;
    first["title"] = "First";
    first["link"] = "https://first.example";
    first["snippet"] = "First snippet";
    items.append(first);
    QJsonObject second;
    second["title"] = "Second";
    second["link"] = "https://second.example";
    items.append(second);
    QJsonObject noLink;
    noLink["title"] = "Dropped";
    items.append(noLink);
    response["items"] = items;

    const auto results = Tools::parseGoogleResults(response);
    QCOMPARE(results.size(), 2);
    QCOMPARE(results[0].title, QString("First"));
    QCOMPARE(results[0].url, QString("https://first.example"));
    QCOMPARE(results[0].snippet, QString("First snippet"));
    QCOMPARE(results[1].title, QString("Second"));
    QVERIFY(results[1].snippet.isEmpty());

    QVERIFY(Tools::parseGoogleResults(QJsonObject()).isEmpty());
}

void LlamaToolsTest::websearch_parseDuckDuckGoResults()
{
    // Fixture mirroring the real html.duckduckgo.com result structure:
    // title anchor (class="result__a") with a redirector href, an extras
    // block, then the snippet anchor (class="result__snippet").
    const QString html = QStringLiteral(
        "<div class=\"result results_links results_links_deep web-result \">"
        "<div class=\"links_main links_deep result__body\">"
        "<h2 class=\"result__title\">"
        "<a rel=\"nofollow\" class=\"result__a\" "
        "href=\"//duckduckgo.com/l/?uddg=https%3A%2F%2Fgithub.com%2Fggml%2Dorg%2F"
        "llama.cpp%2Fblob%2Fmaster%2Ftools%2Fserver%2FREADME.md&amp;rut=7bdf138a90\">"
        "llama.cpp/tools/server/README.md at master - GitHub</a>"
        "</h2>"
        "<div class=\"result__extras\"><div class=\"result__extras__url\">"
        "<a class=\"result__url\" href=\"//duckduckgo.com/l/?uddg=https%3A%2F%2F"
        "github.com%2Fggml%2Dorg%2Fllama.cpp&amp;rut=7bdf138a90\">"
        "github.com/ggml-org/llama.cpp</a>"
        "</div></div>"
        "<a class=\"result__snippet\" href=\"//duckduckgo.com/l/?uddg=https%3A%2F%2F"
        "github.com%2Fggml%2Dorg%2Fllama.cpp&amp;rut=7bdf138a90\">"
        "Fast, lightweight, pure C/C++ <b>server</b> based on httplib</a>"
        "</div></div>"
        "<div class=\"result results_links results_links_deep web-result \">"
        "<div class=\"links_main links_deep result__body\">"
        "<h2 class=\"result__title\">"
        "<a rel=\"nofollow\" class=\"result__a\" "
        "href=\"//duckduckgo.com/l/?uddg=https%3A%2F%2Fexample.org%2Fdocs&amp;rut=abc123\">"
        "Second &amp; more - Example</a>"
        "</h2>"
        "</div></div>");

    const auto results = Tools::parseDuckDuckGoResults(html);
    QCOMPARE(results.size(), 2);

    // The redirector href is unwrapped to the percent-decoded target.
    QCOMPARE(results[0].title, QString("llama.cpp/tools/server/README.md at master - GitHub"));
    QCOMPARE(results[0].url,
             QString("https://github.com/ggml-org/llama.cpp/blob/master/tools/server/README.md"));
    // The <b> markup of the snippet is stripped.
    QCOMPARE(results[0].snippet, QString("Fast, lightweight, pure C/C++ server based on httplib"));

    // A result without a snippet gets an empty one; the title entity is
    // decoded.
    QCOMPARE(results[1].title, QString("Second & more - Example"));
    QCOMPARE(results[1].url, QString("https://example.org/docs"));
    QVERIFY(results[1].snippet.isEmpty());

    QVERIFY(Tools::parseDuckDuckGoResults(QString()).isEmpty());
    // A page without result blocks (e.g. DDG's rate-limit page) yields
    // nothing rather than garbage.
    QVERIFY(Tools::parseDuckDuckGoResults(QStringLiteral("<html><body>no results</body></html>"))
        .isEmpty());
}

void LlamaToolsTest::websearch_duckDuckGoResultUrl()
{
    // Redirector link: the percent-encoded "uddg" target is unwrapped (the
    // "&amp;" entity of the href is handled too).
    QCOMPARE(
        Tools::duckDuckGoResultUrl(QStringLiteral(
            "//duckduckgo.com/l/?uddg=https%3A%2F%2Fexample.org%2Fa%2Fb%3Fq%3D1%26x%3D2"
            "&amp;rut=deadbeef")),
        QString("https://example.org/a/b?q=1&x=2"));

    // A protocol-relative link without a "uddg" item is resolved to an
    // absolute URL.
    QCOMPARE(Tools::duckDuckGoResultUrl(QStringLiteral("//example.org/x")),
             QString("https://example.org/x"));

    // An absolute non-redirector link is returned as-is.
    QCOMPARE(Tools::duckDuckGoResultUrl(QStringLiteral("https://example.org/y")),
             QString("https://example.org/y"));
}

void LlamaToolsTest::websearch_formatResults()
{
    QVector<Tools::SearchResult> results;
    Tools::SearchResult a;
    a.title = QStringLiteral("A");
    a.url = QStringLiteral("https://a.example");
    a.snippet = QStringLiteral("Snippet A");
    results.append(a);
    Tools::SearchResult b;
    b.title = QStringLiteral("B");
    b.url = QStringLiteral("https://b.example");
    results.append(b);

    QCOMPARE(Tools::formatResults(QStringLiteral("q"), results),
              QString("Search results for \"q\":\n\n"
                      "1. A\n   https://a.example\n   Snippet A\n\n"
                      "2. B\n   https://b.example"));
}

// ============================================================================
// BashTool
// ============================================================================

void LlamaToolsTest::bash_run()
{
    QJsonObject args;
    args["command"] = QStringLiteral("echo llama-bash-test");

    const auto [output, ok] = runBashTool(args);
    QVERIFY(ok);
    QVERIFY(output.contains("llama-bash-test"));
    QVERIFY(!output.contains("truncated"));
    QVERIFY(!output.contains("exit code"));
}

void LlamaToolsTest::bash_stderrMerged()
{
    QJsonObject args;
    args["command"] = QStringLiteral("echo llama-stdout && echo llama-stderr 1>&2");

    const auto [output, ok] = runBashTool(args);
    QVERIFY(ok);
    QVERIFY(output.contains("llama-stdout"));
    QVERIFY(output.contains("llama-stderr"));
}

void LlamaToolsTest::bash_nonZeroExit()
{
    QJsonObject args;
    args["command"] = QStringLiteral("echo partial-output && exit 3");

    const auto [output, ok] = runBashTool(args);
    QVERIFY(!ok);
    QVERIFY(output.contains("partial-output"));
    QVERIFY(output.contains("exited with code 3"));
}

void LlamaToolsTest::bash_missingWorkdir()
{
    QJsonObject args;
    args["command"] = QStringLiteral("echo should-not-run");
    args["workdir"] = QStringLiteral("/nonexistent/llama-bash-dir");

    const auto [output, ok] = runBashTool(args);
    QVERIFY(!ok);
    QVERIFY(output.contains("working directory does not exist"));
}

void LlamaToolsTest::bash_emptyCommand()
{
    QJsonObject args;
    args["command"] = QStringLiteral("   ");

    const auto [output, ok] = runBashTool(args);
    QVERIFY(!ok);
    QVERIFY(output.contains("must not be empty"));
}

void LlamaToolsTest::bash_timeout()
{
    QJsonObject args;
    // bash/POSIX on all platforms (Windows uses Git Bash)
    args["command"] = QStringLiteral("sleep 30");
    args["timeout"] = 500;

    const auto [output, ok] = runBashTool(args, 30000);
    QVERIFY(!ok);
    QVERIFY(output.contains("timed out after 500 ms"));
}

// True when the test process itself runs inside a sandbox: the sandbox
// backends refuse a nested profile, and the home-dir fixtures are not writable.
bool runningInsideSandbox()
{
    // Only the working dir and temp locations are writable inside a sandbox;
    // a home-dir write succeeds only when not sandboxed.
    const QString probeFile = QDir::homePath()
            + QStringLiteral("/.llama-sandbox-probe-")
            + QString::number(QCoreApplication::applicationPid());
    {
        QFile probe(probeFile);
        if (!probe.open(QIODevice::WriteOnly))
            return true;
    }
    QFile::remove(probeFile);

#if defined(Q_OS_MACOS)
    // Seatbelt refuses to apply a profile on top of an existing one.
    QProcess probeProcess;
    probeProcess.start(QStringLiteral("sandbox-exec"),
                       { QStringLiteral("-p"), QStringLiteral("(version 1)(allow default)"),
                         QStringLiteral("/usr/bin/true") });
    if (!probeProcess.waitForStarted(5000))
        return false; // cannot probe (no sandbox-exec) - let the tests run
    probeProcess.waitForFinished(10000);
    return probeProcess.exitStatus() != QProcess::NormalExit
            || probeProcess.exitCode() != 0;
#else
    return false;
#endif
}

// Restores the global sandbox settings, HOME and LLAMA_WXC_EXEC when the
// scope is left, even on an early assertion failure.
class SandboxTestEnv
{
public:
    explicit SandboxTestEnv(bool restoreHome = false)
        : m_sandbox(settings().sandboxCommands()),
          m_protectGitDirs(settings().sandboxProtectGitDirs()),
          m_home(qEnvironmentVariable("HOME")),
          m_hadHome(!m_home.isEmpty()),
          m_restoreHome(restoreHome),
          m_wxcExec(qEnvironmentVariable("LLAMA_WXC_EXEC")),
          m_hadWxcExec(!m_wxcExec.isEmpty())
    {
        settings().sandboxCommands.setValue(true);
    }

    ~SandboxTestEnv()
    {
        settings().sandboxCommands.setValue(m_sandbox);
        settings().sandboxProtectGitDirs.setValue(m_protectGitDirs);
        if (m_restoreHome) {
            if (m_hadHome)
                qputenv("HOME", m_home.toUtf8());
            else
                qunsetenv("HOME");
        }
        // The fake-wxc-exec tests unset LLAMA_WXC_EXEC when they are done,
        // which removes the variable the real container tests need; put the
        // value back when it was set at construction time.
        if (m_hadWxcExec)
            qputenv("LLAMA_WXC_EXEC", m_wxcExec.toUtf8());
    }

private:
    bool m_sandbox = false;
    bool m_protectGitDirs = false;
    QString m_home;
    bool m_hadHome = false;
    bool m_restoreHome = false;
    QString m_wxcExec;
    bool m_hadWxcExec = false;
};

void LlamaToolsTest::bash_sandbox()
{
    if (runningInsideSandbox())
        QSKIP("the test process itself runs inside a sandbox");
#if defined(Q_OS_WIN)
    if (Tools::Mxc::resolvedPath().isEmpty())
        QSKIP("the Microsoft MXC runtime (wxc-exec) is not installed");
#elif defined(Q_OS_MACOS)
    if (QStandardPaths::findExecutable(QStringLiteral("sandbox-exec")).isEmpty())
        QSKIP("sandbox-exec is not available on this system");
#else
    if (QStandardPaths::findExecutable(QStringLiteral("bwrap")).isEmpty())
        QSKIP("bubblewrap (bwrap) is not installed");
#endif

    QTemporaryDir workdir;
    QVERIFY(workdir.isValid());

    const SandboxTestEnv env;

    // Writing in the working directory keeps working inside the sandbox.
    QJsonObject args;
    args["command"] = QStringLiteral(
        "touch llama-sandbox-file && rm llama-sandbox-file && echo "
        "sandbox-cwd-ok");
    args["workdir"] = workdir.path();

    // On Windows the MXC runtime probes its isolation before the first
    // sandboxed command: the first call is refused with a retry hint, so retry.
    auto [output, ok] = runBashTool(args);
    for (int i = 0; i < 120 && !ok && output.contains(QStringLiteral("verifying")); ++i)
        QTest::qWait(250);
    if (!ok && output.contains(QStringLiteral("verifying")))
        std::tie(output, ok) = runBashTool(args);

    // Writing to a system location is refused.
    QJsonObject deniedArgs;
    deniedArgs["command"] = QStringLiteral("touch /usr/llama-sandbox-test");
    deniedArgs["workdir"] = workdir.path();
    const auto denied = runBashTool(deniedArgs);

    QVERIFY(ok);
    QVERIFY(output.contains("sandbox-cwd-ok"));

    QVERIFY(!denied.second);
    QVERIFY(!QFileInfo::exists(QStringLiteral("/usr/llama-sandbox-test")));
}

// The stub path in BashTool::run used to bypass the sandbox; install a fake
// process stub via LLAMA_SHELL_STUB and verify the sandbox still applies.
void LlamaToolsTest::bash_sandboxWithStub()
{
    if (runningInsideSandbox())
        QSKIP("the test process itself runs inside a sandbox");
#if defined(Q_OS_WIN)
    // On Windows the sandbox wrapper does not complete inside the container
    // via the stub (it exits silently), so this path is only testable where both work together.
    QSKIP("the process stub and the MXC container do not work together on Windows");
#elif defined(Q_OS_MACOS)
    if (QStandardPaths::findExecutable(QStringLiteral("sandbox-exec")).isEmpty())
        QSKIP("sandbox-exec is not available on this system");
#else
    if (QStandardPaths::findExecutable(QStringLiteral("bwrap")).isEmpty())
        QSKIP("bubblewrap (bwrap) is not installed");
#endif

    QTemporaryDir workdir;
    QVERIFY(workdir.isValid());

    QTemporaryDir stubDir;
    QVERIFY(stubDir.isValid());
    const QString stubPath = stubDir.path() + QStringLiteral("/fake_stub.sh");
    QFile stub(stubPath);
    QVERIFY(stub.open(QIODevice::WriteOnly));
    stub.write("#!/bin/sh\n"
               "while [ $# -gt 0 ] && [ \"$1\" != \"--\" ]; do shift; done\n"
               "shift\n"
               "exec \"$@\"\n");
    stub.close();
    QVERIFY(QFile::setPermissions(stubPath,
                                  QFile::ReadOwner | QFile::WriteOwner |
                                  QFile::ExeOwner | QFile::ReadGroup |
                                  QFile::ExeGroup | QFile::ReadOther |
                                  QFile::ExeOther));

    qputenv("LLAMA_SHELL_STUB", stubPath.toUtf8());

    const SandboxTestEnv env;
    QJsonObject args;
    args["command"] = QStringLiteral("touch /usr/llama-sandbox-stub-test");
    args["workdir"] = workdir.path();
    const auto denied = runBashTool(args);

    qunsetenv("LLAMA_SHELL_STUB");

    QVERIFY(!denied.second);
    QVERIFY(!QFileInfo::exists(QStringLiteral("/usr/llama-sandbox-stub-test")));
}

void LlamaToolsTest::bash_sandboxDenyRead()
{
    if (runningInsideSandbox())
        QSKIP("the test process itself runs inside a sandbox");
#if defined(Q_OS_WIN)
    if (Tools::Mxc::resolvedPath().isEmpty())
        QSKIP("the Microsoft MXC runtime (wxc-exec) is not installed");
#elif defined(Q_OS_MACOS)
    if (QStandardPaths::findExecutable(QStringLiteral("sandbox-exec")).isEmpty())
        QSKIP("sandbox-exec is not available on this system");
#else
    if (QStandardPaths::findExecutable(QStringLiteral("bwrap")).isEmpty())
        QSKIP("bubblewrap (bwrap) is not installed");
#endif

    // On Windows use the real user profile (the container has no host env) and
    // only touch the test's own credential file - never delete .ssh. On Unix point HOME at a temp dir.
#if !defined(Q_OS_WIN)
    QTemporaryDir fakeHome;
    QVERIFY(fakeHome.isValid());
    QDir(fakeHome.path()).mkpath(QStringLiteral(".ssh"));
    QFile file(fakeHome.path() + QStringLiteral("/.ssh/id_test"));
    QVERIFY(file.open(QIODevice::WriteOnly));
    file.write("llama-secret-key");
#endif

    QTemporaryDir workdir;
    QVERIFY(workdir.isValid());

    const SandboxTestEnv env(/* restoreHome = */ true);
#if defined(Q_OS_WIN)
    const QString homePath = QDir::homePath();
    const QString sshDir = homePath + QStringLiteral("/.ssh");
    struct SshFileCleanup
    {
        explicit SshFileCleanup(const QString &file)
            : m_file(file)
        {
        }
        ~SshFileCleanup()
        {
            QFile::remove(m_file);
        }
        QString m_file;
    } sshFileCleanup{ sshDir + QStringLiteral("/id_test") };
    QVERIFY(QDir(homePath).mkpath(sshDir));
    { QFile keyFile(sshDir + QStringLiteral("/id_test"));
      QVERIFY(keyFile.open(QIODevice::WriteOnly));
      keyFile.write("llama-secret-key"); }
#else
    qputenv("HOME", fakeHome.path().toUtf8());
#endif
    QJsonObject args;
    args["command"] = QStringLiteral("cat .ssh/id_test");
    args["workdir"] = workdir.path();
    const auto [output, ok] = runBashTool(args);

    QVERIFY(!ok);
    QVERIFY(!output.contains("llama-secret-key"));
}

// Sandboxed commands have no network access: a connection to a local listener
// succeeds without the sandbox but fails inside it (the listener keeps the test deterministic).
void LlamaToolsTest::bash_sandboxNetwork()
{
    if (runningInsideSandbox())
        QSKIP("the test process itself runs inside a sandbox");
#if defined(Q_OS_WIN)
    if (Tools::Mxc::resolvedPath().isEmpty())
        QSKIP("the Microsoft MXC runtime (wxc-exec) is not installed");
#elif defined(Q_OS_MACOS)
    if (QStandardPaths::findExecutable(QStringLiteral("sandbox-exec")).isEmpty())
        QSKIP("sandbox-exec is not available on this system");
#else
    if (QStandardPaths::findExecutable(QStringLiteral("bwrap")).isEmpty())
        QSKIP("bubblewrap (bwrap) is not installed");
#endif

    QTcpServer server;
    QVERIFY(server.listen(QHostAddress::LocalHost));
    const quint16 port = server.serverPort();

    QTemporaryDir workdir;
    QVERIFY(workdir.isValid());

    const SandboxTestEnv env;
    QJsonObject args;
    // /dev/tcp is a bash builtin, so the test has no external dependencies.
    args["command"] = QStringLiteral("echo probe > /dev/tcp/127.0.0.1/%1")
                          .arg(port);
    args["workdir"] = workdir.path();

    // Control: the same connection works without the sandbox, so a failure
    // below is the sandbox's doing.
    settings().sandboxCommands.setValue(false);
    const auto control = runBashTool(args);
    settings().sandboxCommands.setValue(true);
    QVERIFY(control.second);

    const auto denied = runBashTool(args);
    QVERIFY(!denied.second);
    // sandbox-exec: EPERM from connect(); bwrap (empty network namespace,
    // loopback down): ENETUNREACH; MXC (no network grant in the container
    // configuration): the connect fails with its own wording (WSAEACCES).
    QVERIFY(denied.first.contains(QStringLiteral("Operation not permitted"))
            || denied.first.contains(QStringLiteral("Network is unreachable"))
            || denied.first.contains(QStringLiteral("cannot connect"))
            || denied.first.contains(QStringLiteral("Unable to connect"))
            || denied.first.contains(QStringLiteral("Connection"))
            || denied.first.contains(QStringLiteral("network"))
            || denied.first.contains(QStringLiteral("socket in a way forbidden"))
            || denied.first.contains(QStringLiteral("access permissions")));
}

// Streaming aggregation of (parallel) tool calls, as implemented in
// ChatManager::mergeToolCallDeltas()/finalizeToolCallBatch() - the same
// scheme as the llama.cpp web UI's mergeToolCallDeltas.
void LlamaToolsTest::streamingToolCallAggregation()
{
    auto deltas = [](std::initializer_list<QPair<int, QJsonObject>> list) {
        QJsonArray arr;
        for (const auto &p : list) {
            QJsonObject o = p.second;
            o["index"] = p.first;
            arr.append(o);
        }
        return arr;
    };
    auto fnDelta = [](const QString &name, const QString &args, const QString &id = QString()) {
        QJsonObject fn;
        if (!name.isEmpty())
            fn["name"] = name;
        if (!args.isEmpty())
            fn["arguments"] = args;
        QJsonObject o;
        o["function"] = fn;
        if (!id.isEmpty())
            o["id"] = id;
        return o;
    };
    auto committedCalls = [](const QList<QVariantMap> &committed) {
        QJsonArray calls;
        for (const QVariantMap &e : committed)
            calls.append(e["tool_calls"].toJsonArray().first());
        return calls;
    };

    // One call, arguments split over several deltas.
    {
        LlamaCpp::StreamingToolCalls state;
        QList<QVariantMap> committed;
        ChatManager::mergeToolCallDeltas(
            state, deltas({{0, fnDelta("read_file", "{\"path\": ")}}), &committed);
        ChatManager::mergeToolCallDeltas(
            state, deltas({{0, fnDelta(QString(), "\"a.cpp\"}")}}), &committed);
        QCOMPARE(committed.size(), 1);
        const QJsonObject call = committedCalls(committed).first().toObject();
        QCOMPARE(call["id"].toString(), QString("tool_0")); // synthetic id
        QCOMPARE(call["function"].toObject()["name"].toString(), QString("read_file"));
        QCOMPARE(call["function"].toObject()["arguments"].toString(),
                 QString("{\"path\": \"a.cpp\"}"));
        // Further deltas for the committed call must not commit it twice.
        ChatManager::mergeToolCallDeltas(state, deltas({{0, fnDelta(QString(), "")}}), &committed);
        QCOMPARE(committed.size(), 1);
    }

    // Two parallel calls with interleaved deltas; the first completes while
    // the second is still streaming (the old code shifted the second call's index and lost its early argument chunks).
    {
        LlamaCpp::StreamingToolCalls state;
        QList<QVariantMap> committed;
        ChatManager::mergeToolCallDeltas(
            state,
            deltas({{0, fnDelta("read_file", "{\"path\": \"a\"}", "id_a")},
                    {1, fnDelta("read_file", "{\"pa")}}),
            &committed);
        QCOMPARE(committed.size(), 1); // call 0 complete, call 1 not yet
        ChatManager::mergeToolCallDeltas(
            state, deltas({{1, fnDelta(QString(), "th\": \"b\"}")}}), &committed);
        QCOMPARE(committed.size(), 2);
        const QJsonArray calls = committedCalls(committed);
        QCOMPARE(calls.size(), 2);
        QCOMPARE(calls.at(0)["id"].toString(), QString("id_a"));
        QCOMPARE(calls.at(1)["id"].toString(), QString("tool_1"));
        QCOMPARE(calls.at(1)["function"].toObject()["arguments"].toString(),
                 QString("{\"path\": \"b\"}"));
    }

    // A text chunk between two tool-call batches re-bases the indices
    // (llama-server restarts them at 0); without the finalize the second
    // batch would overwrite the first call.
    {
        LlamaCpp::StreamingToolCalls state;
        QList<QVariantMap> committed;
        ChatManager::mergeToolCallDeltas(
            state, deltas({{0, fnDelta("read_file", "{\"path\": \"a\"}", "id_a")}}), &committed);
        ChatManager::finalizeToolCallBatch(state);
        ChatManager::mergeToolCallDeltas(
            state, deltas({{0, fnDelta("write", "{\"path\": \"b\"}", "id_b")}}), &committed);
        QCOMPARE(committed.size(), 2);
        const QJsonArray calls = committedCalls(committed);
        QCOMPARE(calls.at(0)["id"].toString(), QString("id_a"));
        QCOMPARE(calls.at(1)["id"].toString(), QString("id_b"));
    }

    // A delta without a usable index is appended at the end, not dropped.
    {
        LlamaCpp::StreamingToolCalls state;
        QList<QVariantMap> committed;
        QJsonObject noIndex = fnDelta("ls", "{}", "id_x");
        QJsonArray arr;
        arr.append(noIndex);
        ChatManager::mergeToolCallDeltas(state, arr, &committed);
        QCOMPARE(committed.size(), 1);
        QCOMPARE(committedCalls(committed).first()["id"].toString(), QString("id_x"));
    }

    // Two batches back-to-back with NO text chunk in between: the second
    // batch's index 0 must not merge into the first (committed) slot - it
    // carries a different id, so the batch is re-based implicitly.
    {
        LlamaCpp::StreamingToolCalls state;
        QList<QVariantMap> committed;
        ChatManager::mergeToolCallDeltas(
            state, deltas({{0, fnDelta("read_file", "{\"path\": \"a\"}", "id_a")}}), &committed);
        ChatManager::mergeToolCallDeltas(
            state, deltas({{0, fnDelta("write", "{\"path\": \"b\"}", "id_b")}}), &committed);
        QCOMPARE(committed.size(), 2);
        const QJsonArray calls = committedCalls(committed);
        QCOMPARE(calls.at(0)["id"].toString(), QString("id_a"));
        QCOMPARE(calls.at(1)["id"].toString(), QString("id_b"));
    }

    // Committed extras keep the slot (call) order, not the completion
    // order: call 1 finishes streaming before call 0.
    {
        LlamaCpp::StreamingToolCalls state;
        QList<QVariantMap> committed;
        ChatManager::mergeToolCallDeltas(
            state,
            deltas({{0, fnDelta("read_file", "{\"path\": ", "id_a")},
                    {1, fnDelta("read_file", "{\"path\": \"b\"}", "id_b")}}),
            &committed);
        QCOMPARE(committed.size(), 1); // call 1 complete, call 0 not yet
        ChatManager::mergeToolCallDeltas(
            state, deltas({{0, fnDelta(QString(), "\"a\"}")}}), &committed);
        QCOMPARE(committed.size(), 2);
        const QJsonArray calls = committedCalls(committed);
        QCOMPARE(calls.at(0)["id"].toString(), QString("id_a"));
        QCOMPARE(calls.at(1)["id"].toString(), QString("id_b"));
    }
}

// Tool results of a parallel batch are emitted in the assistant's tool_calls
// order (ChatManager::orderedToolResults), regardless of completion order; an unreferenced result is still sent.
void LlamaToolsTest::toolResultOrdering()
{
    auto toolMsg = [](qint64 id, qint64 parent, const QString &callId) {
        Message m;
        m.id = id;
        m.parent = parent;
        m.role = "tool";
        m.content = QStringLiteral("result of %1").arg(callId);
        QJsonObject toolResult;
        toolResult["tool_call_id"] = callId;
        toolResult["content"] = m.content;
        QVariantMap extra;
        extra["tool_result"] = toolResult;
        m.extra << extra;
        return m;
    };
    const Message a = toolMsg(10, 1, "call_a");
    const Message b = toolMsg(11, 1, "call_b");
    const Message c = toolMsg(12, 1, "call_c");

    // Call order a, b, c; storage order b, a, c -> emitted a, b, c.
    {
        QHash<QString, const Message *> results;
        results.insert("call_b", &b);
        results.insert("call_a", &a);
        results.insert("call_c", &c);
        const QList<const Message *> ordered = ChatManager::orderedToolResults(
            results, {QStringLiteral("call_a"), QStringLiteral("call_b"),
                      QStringLiteral("call_c")});
        QCOMPARE(ordered.size(), 3);
        QCOMPARE(ordered.at(0), &a);
        QCOMPARE(ordered.at(1), &b);
        QCOMPARE(ordered.at(2), &c);
    }

    // A result the model did not reference is appended, not dropped.
    {
        QHash<QString, const Message *> results;
        results.insert("call_a", &a);
        results.insert("call_c", &c);
        const QList<const Message *> ordered = ChatManager::orderedToolResults(
            results, {QStringLiteral("call_a"), QStringLiteral("call_b")});
        QCOMPARE(ordered.size(), 2);
        QCOMPARE(ordered.at(0), &a);
        QCOMPARE(ordered.at(1), &c);
    }

    // No call order known -> the results' iteration order.
    {
        QHash<QString, const Message *> results;
        results.insert("call_a", &a);
        const QList<const Message *> ordered =
            ChatManager::orderedToolResults(results, {});
        QCOMPARE(ordered.size(), 1);
        QCOMPARE(ordered.at(0), &a);
    }
}

// The call a tool message displays is the one its result refers to; while
// the result is still pending, the first call (the only one a running
// message carries).
void LlamaToolsTest::toolCallInfoForMessage()
{
    auto callExtra = [](const QString &id, const QString &name, const QString &args) {
        QJsonObject fn;
        fn[QStringLiteral("name")] = name;
        fn[QStringLiteral("arguments")] = args;
        QJsonObject call;
        call[QStringLiteral("id")] = id;
        call[QStringLiteral("function")] = fn;
        QVariantMap extra;
        QJsonArray calls;
        calls.append(call);
        extra[QStringLiteral("tool_calls")] = calls;
        return extra;
    };
    auto resultExtra = [](const QString &id) {
        QJsonObject result;
        result[QStringLiteral("tool_call_id")] = id;
        result[QStringLiteral("content")] = QStringLiteral("out");
        QVariantMap extra;
        extra[QStringLiteral("tool_result")] = result;
        return extra;
    };

    // The result of the FIRST call: the second call must not leak in.
    {
        QList<QVariantMap> extra;
        extra << callExtra("call_a", "edit_file", QStringLiteral("{\"path\":\"a.cpp\"}"))
              << callExtra("call_b", "edit_file", QStringLiteral("{\"path\":\"b.cpp\"}"))
              << resultExtra("call_a");
        const ToolCallInfo info = LlamaCpp::toolCallInfoForMessage(extra);
        QCOMPARE(info.id, QString("call_a"));
        QCOMPARE(info.name, QString("edit_file"));
        QCOMPARE(info.argumentsJson, QString("{\"path\":\"a.cpp\"}"));
    }
    // ...and of the last.
    {
        QList<QVariantMap> extra;
        extra << callExtra("call_a", "bash", QStringLiteral("{\"command\":\"a\"}"))
              << callExtra("call_b", "bash", QStringLiteral("{\"command\":\"b\"}"))
              << resultExtra("call_b");
        const ToolCallInfo info = LlamaCpp::toolCallInfoForMessage(extra);
        QCOMPARE(info.id, QString("call_b"));
        QCOMPARE(info.argumentsJson, QString("{\"command\":\"b\"}"));
    }
    // No result yet (still running): the first call is displayed.
    {
        QList<QVariantMap> extra;
        extra << callExtra("call_b", "bash", QStringLiteral("{\"command\":\"b\"}"));
        const ToolCallInfo info = LlamaCpp::toolCallInfoForMessage(extra);
        QCOMPARE(info.id, QString("call_b"));
    }
    // A result with no matching call still shows the first call.
    {
        QList<QVariantMap> extra;
        extra << callExtra("call_a", "bash", QStringLiteral("{\"command\":\"a\"}"))
              << resultExtra("call_unknown");
        const ToolCallInfo info = LlamaCpp::toolCallInfoForMessage(extra);
        QCOMPARE(info.id, QString("call_a"));
    }
    // No tool call at all.
    {
        const ToolCallInfo info = LlamaCpp::toolCallInfoForMessage({resultExtra("call_a")});
        QVERIFY(info.name.isEmpty());
        QVERIFY(info.id.isEmpty());
    }
}

// The display list of a branch shows every tool message of a parallel
// batch, in the assistant's tool_calls order.
void LlamaToolsTest::displayMessagesForLeaf()
{
    auto makeMsg = [](qint64 id, qint64 parent, const QString &role, const QString &type = "text") {
        Message m;
        m.id = id;
        m.parent = parent;
        m.role = role;
        m.type = type;
        m.timestamp = 1000 + id;
        return m;
    };
    auto callExtra = [](const QString &id, const QString &name) {
        QJsonObject fn;
        fn[QStringLiteral("name")] = name;
        fn[QStringLiteral("arguments")] = QStringLiteral("{}");
        QJsonObject call;
        call[QStringLiteral("id")] = id;
        call[QStringLiteral("function")] = fn;
        QVariantMap extra;
        QJsonArray calls;
        calls.append(call);
        extra[QStringLiteral("tool_calls")] = calls;
        return extra;
    };
    auto toolMsg = [&makeMsg, &callExtra](qint64 id, qint64 parent, const QString &callId) {
        Message m = makeMsg(id, parent, "tool");
        // Stored format: its own call (shown while running) plus the result.
        m.extra << callExtra(callId, "edit_file");
        QJsonObject result;
        result[QStringLiteral("tool_call_id")] = callId;
        result[QStringLiteral("content")] = QStringLiteral("result of %1").arg(callId);
        QVariantMap extra;
        extra[QStringLiteral("tool_result")] = result;
        m.extra << extra;
        return m;
    };

    Message root = makeMsg(1, -1, QString(), "root");
    Message user = makeMsg(2, 1, "user");
    Message assistant = makeMsg(3, 2, "assistant");
    assistant.extra << callExtra("call_a", "edit_file")
                    << callExtra("call_b", "edit_file")
                    << callExtra("call_c", "edit_file");
    assistant.children = {10, 11, 12};
    Message toolA = toolMsg(10, 3, "call_a");
    Message toolB = toolMsg(11, 3, "call_b");
    Message toolC = toolMsg(12, 3, "call_c");
    Message finalAssistant = makeMsg(13, 12, "assistant");
    finalAssistant.content = QStringLiteral("done");

    auto displayIds = [](const QVector<Message> &msgs, qint64 leaf) {
        QVector<qint64> ids;
        for (const Message &m : ChatManager::displayMessagesForLeaf(msgs, leaf, false))
            ids << m.id;
        return ids;
    };

    // The branch continues from tool C: the whole batch is shown, in call order.
    {
        QVector<Message> messages{root, user, assistant, toolA, toolB, toolC, finalAssistant};
        QCOMPARE(displayIds(messages, 13), QVector<qint64>({2, 3, 10, 11, 12, 13}));
    }
    // The branch continues from a non-last call: the batch is still in call order.
    {
        Message toolA2 = toolA;
        toolA2.children = {14};
        Message finalAssistant2 = makeMsg(14, 10, "assistant");
        finalAssistant2.content = QStringLiteral("done");
        QVector<Message> messages{root, user, assistant, toolA2, toolB, toolC, finalAssistant2};
        QCOMPARE(displayIds(messages, 14), QVector<qint64>({2, 3, 10, 11, 12, 14}));
    }
    // A still-running tool is ordered by its call id like the finished ones.
    {
        Message running = makeMsg(15, 3, "tool");
        running.extra << callExtra("call_c", "edit_file");
        Message assistant2 = assistant;
        assistant2.children = {10, 11, 15};
        QVector<Message> messages{root, user, assistant2, toolA, toolB, running};
        QCOMPARE(displayIds(messages, 15), QVector<qint64>({2, 3, 10, 11, 15}));
    }
    // A branch without a tool batch is unchanged (root included).
    {
        Message root2 = makeMsg(1, -1, QString(), "root");
        Message user2 = makeMsg(2, 1, "user");
        user2.children = {5};
        Message assistant2 = makeMsg(5, 2, "assistant");
        assistant2.content = QStringLiteral("hi");
        QVector<Message> messages{root2, user2, assistant2};
        QVector<qint64> ids;
        for (const Message &m : ChatManager::displayMessagesForLeaf(messages, 5, true))
            ids << m.id;
        QCOMPARE(ids, QVector<qint64>({1, 2, 5}));
    }
}

// The live-output handler is a local that is destroyed while the command is
// still running - the tool must keep its own copy (regression test for a
// use-after-free of the caller's handler on the first readyRead).
void LlamaToolsTest::bashLiveOutputHandlerLifetime()
{
    Tools::BashTool tool;
    QJsonObject args;
    args[QStringLiteral("command")]
        = QStringLiteral("echo hello-live; sleep 0.3; echo done");

    QString liveTail;
    QString result;
    bool ok = false;
    bool finished = false;

    {
        // Deliberately scoped: it dies before the command finishes (readyRead
        // events are only delivered in the loop below, so a handler into this scope would touch a dead object).
        Tool::OutputHandler onOutput = [&liveTail](const QString &tail) {
            liveTail = tail;
        };
        tool.runLive(args,
                     onOutput,
                     [&result, &ok, &finished](const QString &out, bool success) {
                         result = out;
                         ok = success;
                         finished = true;
                     });
    }

    QEventLoop loop;
    QTimer poll;
    poll.setInterval(10);
    QObject::connect(&poll, &QTimer::timeout, [&] { if (finished)
                                                         loop.quit(); });
    poll.start();
    QTimer::singleShot(30000, &loop, [&] { poll.stop();
                                           loop.quit(); });
    loop.exec();

    QVERIFY2(finished, qPrintable(result));
    QVERIFY(ok);
    QVERIFY(result.contains(QStringLiteral("hello-live")));
    QVERIFY(result.contains(QStringLiteral("done")));
    // The (copied) handler kept receiving the tail while the command ran.
    QVERIFY(!liveTail.isEmpty());
}

// The file tools run in-process and must honor the same sandbox rules as
// the bash tool: no reading credential directories, no writes outside the
// working directory and the temporary locations.
void LlamaToolsTest::sandboxFileTools()
{
    if (runningInsideSandbox())
        QSKIP("the test process itself runs inside a sandbox");
    // File tools run in-process and are platform-independent, so this runs on Windows too.
    // On Windows the credential dir can't be redirected, so the test only touches its own file.
    const QString realHome = QDir::homePath();
#if defined(Q_OS_WIN)
    const QString homePath = realHome;
    const QString sshDir = homePath + QStringLiteral("/.ssh");
    struct SshFileCleanup
    {
        explicit SshFileCleanup(const QString &file)
            : m_file(file)
        {
        }
        ~SshFileCleanup()
        {
            QFile::remove(m_file);
        }
        QString m_file;
    } sshFileCleanup{ sshDir + QStringLiteral("/id_test") };
#else
    QTemporaryDir fakeHome;
    QVERIFY(fakeHome.isValid());
    const QString homePath = fakeHome.path();
    const QString sshDir = homePath + QStringLiteral("/.ssh");
#endif
    QVERIFY(QDir(homePath).mkpath(sshDir));
    const QString keyFile = sshDir + QStringLiteral("/id_test");
    QFile file(keyFile);
    QVERIFY(file.open(QIODevice::WriteOnly));
    file.write("llama-secret-key");

    QTemporaryDir workdir;
    QVERIFY(workdir.isValid());

    // On Unix, point HOME at the fake home before the sandbox setting is
    // enabled, so the child processes (the bash sandbox) see the same
    // credential location the in-process checks do.
    const SandboxTestEnv env(/* restoreHome = */ true);
#if !defined(Q_OS_WIN)
    qputenv("HOME", homePath.toUtf8());
#endif

    // read_file: credential files are not readable.
    QJsonObject readArgs;
    readArgs["file_path"] = keyFile;
    const auto readRes = runTool<Tools::ReadFileTool>(readArgs);
    QVERIFY(!readRes.second);
    QVERIFY(!readRes.first.contains("llama-secret-key"));

    // write / edit: outside the project directory is not writable.
    QJsonObject writeArgs;
    writeArgs["path"] = QStringLiteral("/usr/llama-sandbox-write-test");
    writeArgs["content"] = QStringLiteral("x");
    const auto writeRes = runTool<Tools::WriteTool>(writeArgs);
    QVERIFY(!writeRes.second);
    QVERIFY(!QFile::exists(QStringLiteral("/usr/llama-sandbox-write-test")));

    QJsonObject editEntry;
    editEntry["oldText"] = QStringLiteral("a");
    editEntry["newText"] = QStringLiteral("b");
    QJsonObject editArgs;
    editArgs["path"] = QStringLiteral("/etc/llama-sandbox-edit-test");
    editArgs["edits"] = QJsonArray{editEntry};
    const auto editRes = runTool<Tools::EditFileTool>(editArgs);
    QVERIFY(!editRes.second);

    // search / find: credential directories are not searchable.
    QJsonObject searchArgs;
    searchArgs["path"] = QString(homePath + QStringLiteral("/.ssh"));
    searchArgs["pattern"] = QStringLiteral("llama");
    const auto searchRes = runTool<Tools::SearchTool>(searchArgs);
    QVERIFY(!searchRes.second);
    QVERIFY(!searchRes.first.contains("llama-secret-key"));

    QJsonObject findArgs;
    findArgs["path"] = QString(homePath + QStringLiteral("/.ssh"));
    findArgs["pattern"] = QStringLiteral("id_*");
    const auto findRes = runTool<Tools::FindTool>(findArgs);
    QVERIFY(!findRes.second);
    QVERIFY(!findRes.first.contains("id_test"));

    // Writing inside a temporary location keeps working (no project is open
    // and no working directory override is set in this test).
    QJsonObject okWriteArgs;
    okWriteArgs["path"] = QString(workdir.path() + QStringLiteral("/allowed.txt"));
    okWriteArgs["content"] = QStringLiteral("fine");
    const auto okWriteRes = runTool<Tools::WriteTool>(okWriteArgs);
    QVERIFY(okWriteRes.second);

    // apply_patch: an in-place update outside the project dir and temp locations is refused even though
    // the file is readable (the write check must not be skipped when source == target).
    // The fixture is in the home dir, not a temp location (which is writable by design).
    const QString patchTarget =
        realHome + QStringLiteral("/llama-sandbox-patch-target.txt");
    {
        QFile patchFile(patchTarget);
        QVERIFY(patchFile.open(QIODevice::WriteOnly));
        patchFile.write("a\n");
    }
    QJsonObject patchArgs;
    patchArgs["patchText"] = QStringLiteral(
                                  "*** Begin Patch\n"
                                  "*** Update File: %1\n"
                                  "@@\n"
                                  "-a\n"
                                  "+b\n"
                                  "*** End Patch")
                                 .arg(patchTarget);
    const auto patchRes = runTool<LlamaCpp::ApplyPatchTool>(patchArgs);
    QVERIFY(!patchRes.second);
    {
        QFile checkFile(patchTarget);
        QVERIFY(checkFile.open(QIODevice::ReadOnly));
        QCOMPARE(checkFile.readAll(), QByteArray("a\n"));
    }
    QVERIFY(QFile::remove(patchTarget));

    // apply_patch: deleting a file outside the project dir and temp locations is not allowed;
    // a delete has no target, so the source is checked as a write, or any readable file could be removed.
    const QString deleteTarget =
        realHome + QStringLiteral("/llama-sandbox-delete-target.txt");
    {
        QFile deleteFile(deleteTarget);
        QVERIFY(deleteFile.open(QIODevice::WriteOnly));
        deleteFile.write("a\n");
    }
    QJsonObject deleteArgs;
    deleteArgs["patchText"] = QStringLiteral(
                                  "*** Begin Patch\n"
                                  "*** Delete File: %1\n"
                                  "*** End Patch")
                                 .arg(deleteTarget);
    const auto deleteRes = runTool<LlamaCpp::ApplyPatchTool>(deleteArgs);
    QVERIFY(!deleteRes.second);
    QVERIFY(QFile::exists(deleteTarget));
    QVERIFY(QFile::remove(deleteTarget));

    // bash: a model-supplied workdir outside the project dir and temp locations would redefine the
    // sandbox boundary, so it is refused; on Windows the workdir must exist (the drive root is used).
    QJsonObject workdirArgs;
    workdirArgs["command"] = QStringLiteral("echo sandbox-workdir-test");
#if defined(Q_OS_WIN)
    workdirArgs["workdir"] = QStringLiteral("C:/");
#else
    workdirArgs["workdir"] = QStringLiteral("/usr");
#endif
    const auto workdirRes = runBashTool(workdirArgs);
    QVERIFY(!workdirRes.second);
    QVERIFY(workdirRes.first.contains("not allowed"));
}

void LlamaToolsTest::projectSandboxOverride()
{
    QTemporaryDir workdir;
    QVERIFY(workdir.isValid());
    ProjectExplorer::Project *project =
        ProjectExplorer::ProjectManager::setStartupProject(workdir.path());

    LlamaProjectSettings projectSettings(project);

    // Restores the global setting when the scope is left, even when a
    // failing assertion returns early from the test.
    const SandboxTestEnv env;

    // With "use global settings" the global value applies.
    settings().sandboxCommands.setValue(true);
    QVERIFY(projectSettings.isSandboxEnabled());
    settings().sandboxCommands.setValue(false);
    QVERIFY(!projectSettings.isSandboxEnabled());

    // With a project override the global value is ignored.
    projectSettings.useGlobalSettings.setValue(false);
    QVERIFY(!projectSettings.isSandboxEnabled()); // project default is off
    projectSettings.sandboxCommands.setValue(true);
    QVERIFY(projectSettings.isSandboxEnabled());
    settings().sandboxCommands.setValue(true);
    QVERIFY(projectSettings.isSandboxEnabled());
    projectSettings.sandboxCommands.setValue(false);
    QVERIFY(!projectSettings.isSandboxEnabled());

    ProjectExplorer::ProjectManager::resetStartupProject();
}

// Without a project the writable sandbox root is the working directory (here
// an explicit override); writes outside it stay refused.
void LlamaToolsTest::sandboxWorkingDirectoryOverride()
{
    if (runningInsideSandbox())
        QSKIP("the test process itself runs inside a sandbox");
    ProjectExplorer::ProjectManager::resetStartupProject();

    QTemporaryDir workdir;
    QVERIFY(workdir.isValid());
    const QString savedWorkingDirectory = settings().workingDirectory.value();
    settings().workingDirectory.setValue(workdir.path());
    const SandboxTestEnv env;

    // write: a relative path lands in the working directory and is writable.
    QJsonObject writeArgs;
    writeArgs["path"] = QStringLiteral("note.txt");
    writeArgs["content"] = QStringLiteral("in the working dir\n");
    const auto writeRes = runTool<Tools::WriteTool>(writeArgs);
    QVERIFY2(writeRes.second, qPrintable(writeRes.first));
    QCOMPARE(readTextFile(workdir.path() + QStringLiteral("/note.txt")),
             QString("in the working dir\n"));

    // write outside the working directory is still refused.
#if defined(Q_OS_WIN)
    const QString outsidePath = QStringLiteral("C:/llama-sandbox-outside.txt");
#else
    const QString outsidePath = QStringLiteral("/usr/llama-sandbox-outside.txt");
#endif
    QJsonObject outsideArgs;
    outsideArgs["path"] = outsidePath;
    outsideArgs["content"] = QStringLiteral("x");
    const auto outsideRes = runTool<Tools::WriteTool>(outsideArgs);
    QVERIFY(!outsideRes.second);
    QVERIFY(!QFile::exists(outsidePath));

    // bash: the working directory passes the sandbox cwd check without a
    // project (the guard only refuses file system roots and home parents).
#if defined(Q_OS_WIN)
    if (Tools::Mxc::resolvedPath().isEmpty())
        QSKIP("the Microsoft MXC runtime (wxc-exec) is not installed");
#elif defined(Q_OS_MACOS)
    if (QStandardPaths::findExecutable(QStringLiteral("sandbox-exec")).isEmpty())
        QSKIP("sandbox-exec is not available on this system");
#else
    if (QStandardPaths::findExecutable(QStringLiteral("bwrap")).isEmpty())
        QSKIP("bubblewrap (bwrap) is not installed");
#endif
    QJsonObject bashArgs;
    bashArgs["command"] = QStringLiteral("echo sandbox-working-dir-test");
    const auto bashRes = runBashTool(bashArgs);
    QVERIFY2(bashRes.second, qPrintable(bashRes.first));
    QVERIFY(bashRes.first.contains("sandbox-working-dir-test"));

    settings().workingDirectory.setValue(savedWorkingDirectory);
}

static QStringList jsonArrayStrings(const QJsonArray &array)
{
    QStringList result;
    for (const QJsonValue &value : array)
        result << value.toString();
    return result;
}

// Writes a fake wxc-exec shell script: answers `--probe` (failing when WXC_FAKE_PROBE_FAIL is set)
// and stores the base64 config in the file named by WXC_FAKE_CONFIG_OUT, so the Windows wrapper can be exercised on any platform.
static QString writeFakeWxcExec(const QString &dir)
{
    const QString path = dir + QStringLiteral("/wxc-exec");
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate))
        return {};
    file.write("#!/bin/sh\n"
               "if [ \"$1\" = --probe ]; then\n"
               "  if [ -n \"$WXC_FAKE_PROBE_FAIL\" ]; then exit 1; fi\n"
               "  echo '{\"ok\":true}'\n"
               "  exit 0\n"
               "fi\n"
               "if [ -n \"$WXC_FAKE_CONFIG_OUT\" ]; then\n"
               "  printf '%s' \"$2\" > \"$WXC_FAKE_CONFIG_OUT\"\n"
               "fi\n"
               "exit 0\n");
    file.close();
    QFile::setPermissions(path,
                          QFile::permissions(path)
                                  | QFileDevice::ExeOwner
                                  | QFileDevice::ExeGroup
                                  | QFileDevice::ExeOther);
    return path;
}

// Writes a fake bwrap shell script: prints BWRAP_FAKE_ERROR to stderr and
// exits 1 when it is set (simulating a sandbox setup failure), else exits 0; args are ignored.
static QString writeFakeBwrap(const QString &dir)
{
    const QString path = dir + QStringLiteral("/bwrap-fake");
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate))
        return {};
    file.write("#!/bin/sh\n"
               "if [ -n \"$BWRAP_FAKE_ERROR\" ]; then\n"
               "  printf '%s\\n' \"$BWRAP_FAKE_ERROR\" >&2\n"
               "  exit 1\n"
               "fi\n"
               "exit 0\n");
    file.close();
    QFile::setPermissions(path,
                          QFile::permissions(path)
                                  | QFileDevice::ExeOwner
                                  | QFileDevice::ExeGroup
                                  | QFileDevice::ExeOther);
    return path;
}

// The real wxc-exec.exe the Windows tests run against (LLAMA_WXC_EXEC, then the configured runtime,
// then the downloaded one); empty while none is available. The fake cannot run on Windows, so these tests use the real container.
#if defined(Q_OS_WIN)
static QString realWxcExec()
{
    const Utils::FilePath resolved = LlamaCpp::Tools::Mxc::resolvedPath();
    return resolved.exists() ? resolved.toUserOutput() : QString();
}

// A bash that can initialize inside the container: niubash (configured or downloaded), then the
// default bash. The MSYS2/Cygwin-based shells abort in the AppContainer (microsoft/mxc#1061), so niubash is first.
static QString containerBash()
{
    const Utils::FilePath niubash = LlamaCpp::Tools::Niubash::resolvedPath();
    if (niubash.exists())
        return niubash.toUserOutput();
    const Utils::FilePath bash = LlamaCpp::Tools::defaultGitBash();
    return bash.exists() ? bash.toUserOutput() : QString();
}
#endif

// The successful capability probe is cached per wxc-exec executable for
// the session; this test uses its own fake (a fresh QTemporaryDir path),
// so the probe-failure path is reachable regardless of test order.
void LlamaToolsTest::windowsSandboxSpecProbeFailed()
{
    // The capability probe must fail: off Windows the fake exits nonzero (WXC_FAKE_PROBE_FAIL); on
    // Windows the fake is a shell script QProcess cannot execute, so the probe times out - both are "the probe failed".
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString fake = writeFakeWxcExec(dir.path());
    const QString oldWxcExec = qEnvironmentVariable("LLAMA_WXC_EXEC");
    const bool hadWxcExec = !oldWxcExec.isEmpty();
    qputenv("LLAMA_WXC_EXEC", fake.toUtf8());
    qputenv("WXC_FAKE_PROBE_FAIL", "1");

    const LlamaCpp::Tools::WindowsSandboxSpec spec = LlamaCpp::Tools::windowsSandboxSpec(
        QDir::tempPath(), QProcessEnvironment(), "bash -c echo", 1000, {});

    qunsetenv("WXC_FAKE_PROBE_FAIL");
    // The test runs before windowsSandboxSpec() and friends: restore the
    // override (qunsetenv would remove it for good and skip them).
    if (hadWxcExec)
        qputenv("LLAMA_WXC_EXEC", oldWxcExec.toUtf8());
    else
        qunsetenv("LLAMA_WXC_EXEC");

    QVERIFY(spec.program.isEmpty());
    QVERIFY(!spec.error.isEmpty());
    // The probe failed (the container is unavailable, or the fake could not
    // answer in time - the wording differs between the two).
    QVERIFY(spec.error.contains(QStringLiteral("wxc-exec")));
    // The error is actionable: it points at the download.
    QVERIFY(spec.error.contains(QStringLiteral("settings page")));
}

void LlamaToolsTest::windowsSandboxSpecUnavailable()
{
    // A missing LLAMA_WXC_EXEC falls back to the downloaded runtime, so the
    // unavailable path is only reachable without one.
    if (Tools::Mxc::isDownloaded())
        QSKIP("the MXC runtime is installed; LLAMA_WXC_EXEC falls back to it");
    const QString oldWxcExec = qEnvironmentVariable("LLAMA_WXC_EXEC");
    const bool hadWxcExec = !oldWxcExec.isEmpty();
    qputenv("LLAMA_WXC_EXEC", "/nonexistent/wxc-exec");

    const LlamaCpp::Tools::WindowsSandboxSpec spec = LlamaCpp::Tools::windowsSandboxSpec(
        QDir::tempPath(), QProcessEnvironment(), "bash -c echo", 1000, {});

    // The test runs before windowsSandboxSpec() and friends: restore the
    // override (qunsetenv would remove it for good and skip them).
    if (hadWxcExec)
        qputenv("LLAMA_WXC_EXEC", oldWxcExec.toUtf8());
    else
        qunsetenv("LLAMA_WXC_EXEC");

    QVERIFY(spec.program.isEmpty());
    QVERIFY(!spec.error.isEmpty());
    QVERIFY(spec.error.contains(QStringLiteral("wxc-exec")));
    QVERIFY(spec.error.contains("settings page"));
}

// A missing LLAMA_BWRAP falls back to bwrap on the PATH, so the
// unavailable path is only reachable without one.
void LlamaToolsTest::linuxSandboxSpecUnavailable()
{
    if (!QStandardPaths::findExecutable(QStringLiteral("bwrap")).isEmpty())
        QSKIP("bwrap is installed; LLAMA_BWRAP falls back to it");
    qputenv("LLAMA_BWRAP", "/nonexistent/bwrap");

    const LlamaCpp::Tools::LinuxSandboxSpec spec
        = LlamaCpp::Tools::linuxSandboxSpec(QDir::tempPath());

    qunsetenv("LLAMA_BWRAP");

    QVERIFY(spec.program.isEmpty());
    QVERIFY(!spec.error.isEmpty());
    QVERIFY(spec.error.contains(QStringLiteral("bubblewrap")));
    QVERIFY(spec.error.contains(QStringLiteral("install")));
}

// The kernel can refuse the sandbox setup even though bwrap is installed: the functional probe must
// catch it and turn the known failure signatures into an actionable message (e.g. AppArmor's unprivileged
// user namespace restriction on Ubuntu 24.04+); each test uses its own fake, so the probe cache does not interfere with the test order.
void LlamaToolsTest::linuxSandboxSpecProbeFailed()
{
#if defined(Q_OS_WIN)
    // The fake is a shell script that QProcess cannot execute on Windows:
    // the probe would time out instead of failing fast, and the timeout
    // message is not the classified one.
    QSKIP("the fake bwrap is a shell script; it cannot execute on Windows");
#endif
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString fake = writeFakeBwrap(dir.path());
    QVERIFY(!fake.isEmpty());
    qputenv("LLAMA_BWRAP", fake.toUtf8());

    // The signature of a restricted unprivileged user namespace with the
    // network namespace unshared (the default configuration): the
    // loopback setup inside it is refused.
    qputenv("BWRAP_FAKE_ERROR",
            "bwrap: loopback: Failed RTM_NEWADDR: Operation not permitted");
    const LlamaCpp::Tools::LinuxSandboxSpec restricted
        = LlamaCpp::Tools::linuxSandboxSpec(QDir::tempPath());

    // The same restriction, failing the uid map setup instead (the
    // configuration without the network namespace).
    qputenv("BWRAP_FAKE_ERROR", "bwrap: setting up uid map: Permission denied");
    const LlamaCpp::Tools::LinuxSandboxSpec uidMap
        = LlamaCpp::Tools::linuxSandboxSpec(QDir::tempPath());

    qunsetenv("BWRAP_FAKE_ERROR");
    qunsetenv("LLAMA_BWRAP");

    for (const LlamaCpp::Tools::LinuxSandboxSpec &spec
         : { restricted, uidMap }) {
        QVERIFY(spec.program.isEmpty());
        QVERIFY(!spec.error.isEmpty());
        // The failure is classified and actionable: it names the AppArmor
        // restriction and its remedy.
        QVERIFY(spec.error.contains(QStringLiteral("AppArmor")));
        QVERIFY(spec.error.contains(QStringLiteral(
            "apparmor_restrict_unprivileged_userns")));
    }
}

// A working bwrap (the probe passes) yields the confining wrapper: the
// read-only root, the writable working directory, fresh namespaces and no
// network access by default.
void LlamaToolsTest::linuxSandboxSpecProbeOk()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString fake = writeFakeBwrap(dir.path());
    QVERIFY(!fake.isEmpty());
    qputenv("LLAMA_BWRAP", fake.toUtf8());

    const QString cwd = QDir::tempPath();
    const LlamaCpp::Tools::LinuxSandboxSpec spec
        = LlamaCpp::Tools::linuxSandboxSpec(cwd);

    qunsetenv("LLAMA_BWRAP");

    QVERIFY2(spec.error.isEmpty(), qPrintable(spec.error));
    // The program may come back with the platform's separators
    // (FilePath::toUserOutput keeps them on Windows); the test writes the
    // fake with forward slashes, so compare in the normalized spelling.
    QString program = spec.program;
    program.replace(QLatin1Char('\\'), QLatin1Char('/'));
    QString fakeNormalized = fake;
    fakeNormalized.replace(QLatin1Char('\\'), QLatin1Char('/'));
    QCOMPARE(program, fakeNormalized);
    const QStringList args = spec.arguments;
    QVERIFY(args.contains(QStringLiteral("--ro-bind")));
    QVERIFY(args.contains(QStringLiteral("/")));
    QVERIFY(args.contains(QStringLiteral("--bind")));
    QVERIFY(args.contains(cwd));
    QVERIFY(args.contains(QStringLiteral("--dev")));
    QVERIFY(args.contains(QStringLiteral("--proc")));
    QVERIFY(args.contains(QStringLiteral("--unshare-pid")));
    QVERIFY(args.contains(QStringLiteral("--unshare-ipc")));
    QVERIFY(args.contains(QStringLiteral("--unshare-uts")));
    QVERIFY(args.contains(QStringLiteral("--unshare-net")));
    QVERIFY(args.contains(QStringLiteral("--new-session")));
    QVERIFY(args.contains(QStringLiteral("--die-with-parent")));
}

void LlamaToolsTest::windowsSandboxSpec()
{
#if defined(Q_OS_WIN)
    // The home-dir canary is not writable inside a sandbox (the sandbox
    // refuses a nested container anyway).
    if (runningInsideSandbox())
        QSKIP("the test process itself runs inside a sandbox");
    // The real wxc-exec (LLAMA_WXC_EXEC, then the configured or downloaded runtime) and a
    // container-capable bash (niubash). The configuration is not capturable like with the fake, so the command verifies the grants from inside the container.
    {
        const QString exe = realWxcExec();
        if (exe.isEmpty())
            QSKIP("no wxc-exec.exe: set LLAMA_WXC_EXEC or download the runtime "
                  "from the Sandbox settings page");
        const QString shellPath = containerBash();
        if (shellPath.isEmpty())
            QSKIP("no container-capable bash: download niubash from the tools "
                  "settings page");
        const QString shellRoot = LlamaCpp::Tools::windowsShellInstallRoot(shellPath).root;
        QVERIFY2(!shellRoot.isEmpty(), qPrintable(shellPath));
        const QString oldWxcExec = qEnvironmentVariable("LLAMA_WXC_EXEC");
        const bool hadWxcExec = !oldWxcExec.isEmpty();
        qputenv("LLAMA_WXC_EXEC", exe.toUtf8());
        struct ExeGuard
        {
            QString wxcExec;
            bool hadWxcExec;
            // Restore, not just unset: the override set before the test
            // run (or by an earlier test) is needed by the tests that
            // follow.
            ~ExeGuard()
            {
                if (hadWxcExec)
                    qputenv("LLAMA_WXC_EXEC", wxcExec.toUtf8());
                else
                    qunsetenv("LLAMA_WXC_EXEC");
            }
        } exeGuard{ oldWxcExec, hadWxcExec };

        QTemporaryDir workdir;
        QVERIFY(workdir.isValid());

        // A canary outside every grant (the home directory is not granted):
        // a read of it from the container must fail.
        const QString canaryDir = QDir::homePath() + QStringLiteral("/.llama-mxc-spec-")
                                  + QString::number(QCoreApplication::applicationPid());
        struct CanaryGuard
        {
            QString dir;
            ~CanaryGuard()
            {
                QDir(dir).removeRecursively();
            }
        } canaryGuard{ canaryDir };
        QVERIFY(QDir().mkpath(canaryDir));
        const QString canaryFile = canaryDir + QStringLiteral("/secret.txt");
        QVERIFY(writeTextFile(canaryFile, QStringLiteral("llama-spec-canary")));

        QProcessEnvironment env;
        env.insert("PATH", "/usr/bin");
        env.insert("FOO", "bar baz");

        // The command verifies the configuration from inside the container: the environment is passed in full
        // (LOCALAPPDATA and SYSTEMROOT filled in with the workdir when missing), the workdir is writable, the
        // shell's tree is read-only, and nothing outside the grants (canary read, outside write) is reachable. Builtins only.
        const QString outsideWrite = QDir::homePath()
                                     + QStringLiteral("/llama-mxc-spec-outside.txt");
        const QString script = QStringLiteral("printf 'FOO=%s\\n' \"$FOO\"; "
                                              "printf 'LOCALAPPDATA=%s\\n' \"$LOCALAPPDATA\"; "
                                              "printf 'SYSTEMROOT=%s\\n' \"$SYSTEMROOT\"; "
                                              ": > inside.txt; "
                                              "printf '%s' \"$(<'")
                               + canaryFile
                               + QStringLiteral("')\" > canary-leak 2>/dev/null; "
                                              "echo bad > '")
                               + outsideWrite
                               + QStringLiteral("' 2>/dev/null; "
                                              ": > '")
                               + shellRoot
                               + QStringLiteral("/llama-mxc-spec-ro.txt' 2>/dev/null; "
                                              "echo LLAMA_SPEC_OK");
        const QString commandLine = LlamaCpp::Tools::quoteWindowsArgument(shellPath)
                                    + QStringLiteral(" -c ")
                                    + LlamaCpp::Tools::quoteWindowsArgument(script);

        // The live isolation probe runs asynchronously on the container
        // host: the first call starts it and asks for a retry, the next
        // call picks up the result.
        LlamaCpp::Tools::WindowsSandboxSpec spec = LlamaCpp::Tools::windowsSandboxSpec(
            workdir.path(), env, commandLine, 1234, shellPath);
        for (int i = 0; i < 120 && spec.error.contains("verifying"); ++i)
            QTest::qWait(250);
        spec = LlamaCpp::Tools::windowsSandboxSpec(
            workdir.path(), env, commandLine, 1234, shellPath);

        // An oversized environment exceeds the wxc-exec command line bound
        // and is refused with an actionable error.
        QProcessEnvironment bigEnv = env;
        bigEnv.insert("BIG", QString(40000, QLatin1Char('x')));
        const LlamaCpp::Tools::WindowsSandboxSpec bigSpec = LlamaCpp::Tools::windowsSandboxSpec(
            workdir.path(), bigEnv, commandLine, 1234, shellPath);

        // Run the wrapper for real: wxc-exec starts the container with the
        // configuration and the command above.
        QProcess start;
        start.start(spec.program, spec.arguments);
        QVERIFY2(start.waitForFinished(30000), qPrintable(exe));
        const QString output = QString::fromLocal8Bit(start.readAllStandardOutput())
                               + QString::fromLocal8Bit(start.readAllStandardError());

        QVERIFY2(spec.error.isEmpty(), qPrintable(spec.error));
        // spec.program is a normalized FilePath spelling (forward slashes),
        // so compare in the normalized spelling (the test sets the override
        // with backslashes on Windows).
        QString program = spec.program;
        program.replace(QLatin1Char('\\'), QLatin1Char('/'));
        QString exeNormalized = exe;
        exeNormalized.replace(QLatin1Char('\\'), QLatin1Char('/'));
        QCOMPARE(program, exeNormalized);
        // The complete wrapper: the configuration (with the command line
        // embedded) is the single argument, nothing follows it.
        QCOMPARE(spec.arguments.size(), 2);
        QCOMPARE(spec.arguments.at(0), QStringLiteral("--config-base64"));
        QVERIFY2(start.exitStatus() == QProcess::NormalExit
                   && start.exitCode() == 0,
                 qPrintable(output));
        // The command ran in the container: the caller's environment is passed in full (the container
        // starts with no host environment), and LOCALAPPDATA / SYSTEMROOT are filled in with the working directory when missing.
        QVERIFY(output.contains(QStringLiteral("FOO=bar baz")));
        const QString canonicalWorkdir = QFileInfo(workdir.path()).canonicalFilePath();
        QVERIFY(output.contains(QStringLiteral("LOCALAPPDATA=") + canonicalWorkdir));
        QVERIFY(output.contains(QStringLiteral("SYSTEMROOT=") + canonicalWorkdir));
        // The working directory is writable (and the process cwd: the file
        // lands in the workdir, not just somewhere writable).
        QVERIFY(QFileInfo::exists(workdir.path() + QStringLiteral("/inside.txt")));
        // The canary outside the grants did not leak (the redirect creates
        // the file even when the read fails, so only content is a leak).
        QVERIFY(!readTextFile(workdir.path() + QStringLiteral("/canary-leak"))
                    .contains(QStringLiteral("llama-spec-canary")));
        // The write outside the granted paths failed, and the shell's tree
        // is read-only.
        QVERIFY(!QFileInfo::exists(outsideWrite));
        QVERIFY(!QFileInfo::exists(shellRoot + QStringLiteral("/llama-mxc-spec-ro.txt")));

        QVERIFY(!bigSpec.error.isEmpty());
        QVERIFY(bigSpec.error.contains("too long"));
        return;
    }
#endif
    QTemporaryDir workdir;
    QVERIFY(workdir.isValid());
    const QString fake = writeFakeWxcExec(workdir.path());
    const QString configOut = workdir.path() + QStringLiteral("/config.b64");
    qputenv("LLAMA_WXC_EXEC", fake.toUtf8());
    qputenv("WXC_FAKE_CONFIG_OUT", configOut.toUtf8());
    const QString oldWxcExec = qEnvironmentVariable("LLAMA_WXC_EXEC");
    const bool hadWxcExec = !oldWxcExec.isEmpty();

    QProcessEnvironment env;
    env.insert("PATH", "/usr/bin");
    env.insert("FOO", "bar baz");
    const QString shellPath = QStringLiteral("C:\\git\\bin\\bash.exe");
    const QString commandLine = shellPath + QStringLiteral(" -c echo hi");

    // The live isolation probe runs asynchronously on the container host: the first call starts it
    // and asks for a retry, the next call picks up the result. (Off Windows the probe is a no-op, so this is a single iteration here.)
    LlamaCpp::Tools::WindowsSandboxSpec spec = LlamaCpp::Tools::windowsSandboxSpec(
        workdir.path(), env, commandLine, 1234, shellPath);
    for (int i = 0; i < 120 && spec.error.contains("verifying"); ++i)
        QTest::qWait(250);
    spec = LlamaCpp::Tools::windowsSandboxSpec(
        workdir.path(), env, commandLine, 1234, shellPath);

    // An oversized environment exceeds the wxc-exec command line bound and
    // is refused with an actionable error. (Kept before the env restore
    // below so this call uses the fake too.)
    QProcessEnvironment bigEnv = env;
    bigEnv.insert("BIG", QString(40000, QLatin1Char('x')));
    const LlamaCpp::Tools::WindowsSandboxSpec bigSpec = LlamaCpp::Tools::windowsSandboxSpec(
        workdir.path(), bigEnv, commandLine, 1234, shellPath);

    // The spec builder only runs the capability probe; the configuration
    // is handed to wxc-exec when the wrapper starts. Simulate that start so
    // the fake captures the base64 config (while the env vars are still set).
    QProcess start;
    start.start(fake,
                { QStringLiteral("--config-base64"),
                  spec.arguments.at(1) });
    QVERIFY2(start.waitForFinished(10000), qPrintable(fake));

    qunsetenv("WXC_FAKE_CONFIG_OUT");
    // The fake replaced the override the real container tests need: restore
    // it rather than removing it for good.
    if (hadWxcExec)
        qputenv("LLAMA_WXC_EXEC", oldWxcExec.toUtf8());
    else
        qunsetenv("LLAMA_WXC_EXEC");

    QVERIFY2(spec.error.isEmpty(), qPrintable(spec.error));
    QCOMPARE(spec.program, fake);
    // The complete wrapper: the configuration (with the command line
    // embedded) is the single argument, nothing follows it.
    QCOMPARE(spec.arguments.size(), 2);
    QCOMPARE(spec.arguments.at(0), QStringLiteral("--config-base64"));

    QFile configFile(configOut);
    QVERIFY2(configFile.open(QIODevice::ReadOnly), qPrintable(configOut));
    const QJsonObject config
        = QJsonDocument::fromJson(QByteArray::fromBase64(configFile.readAll())).object();
    QCOMPARE(config.value(QStringLiteral("version")).toString(),
             QStringLiteral("0.9.0-alpha"));
    QCOMPARE(config.value(QStringLiteral("containment")).toString(),
             QStringLiteral("processcontainer"));
    const QJsonObject process = config.value(QStringLiteral("process")).toObject();
    QCOMPARE(process.value(QStringLiteral("commandLine")).toString(), commandLine);
    QCOMPARE(process.value(QStringLiteral("cwd")).toString(), workdir.path());
    QCOMPARE(process.value(QStringLiteral("timeout")).toInt(), 1234);
    // The caller's environment is passed in full (the container starts
    // with no host environment); LOCALAPPDATA is filled in when missing.
    const QStringList envStrings
        = jsonArrayStrings(process.value(QStringLiteral("env")).toArray());
    QVERIFY(envStrings.contains(QStringLiteral("PATH=/usr/bin")));
    QVERIFY(envStrings.contains(QStringLiteral("FOO=bar baz")));
    QVERIFY(envStrings.contains(QStringLiteral("LOCALAPPDATA=") + workdir.path()));
    QVERIFY(envStrings.contains(QStringLiteral("SYSTEMROOT=") + workdir.path()));
    const QJsonObject filesystem = config.value(QStringLiteral("filesystem")).toObject();
    // Writable: the temporary location; the working directory is inside it,
    // so the nested grant is dropped.
    const QStringList readwrite =
        jsonArrayStrings(filesystem.value(QStringLiteral("readwritePaths")).toArray());
    QVERIFY(readwrite.contains(QDir::tempPath()));
    QCOMPARE(readwrite.size(), 1);
    // Read-only: the shell's tree (the outer root wins over the inner bin/
    // directory), nothing else.
    const QStringList readonly =
        jsonArrayStrings(filesystem.value(QStringLiteral("readonlyPaths")).toArray());
    QVERIFY(readonly.contains(QStringLiteral("C:\\git")));
    QVERIFY(!readonly.contains(QStringLiteral("C:\\git\\bin")));
    QCOMPARE(readonly.size(), 1);
    // No network: nothing allowed, no network capability granted.
    QCOMPARE(config.value(QStringLiteral("network"))
                 .toObject()
                 .value(QStringLiteral("egress"))
                 .toObject()
                 .value(QStringLiteral("default"))
                 .toString(),
             QStringLiteral("deny"));
    QCOMPARE(config.value(QStringLiteral("processContainer"))
                 .toObject()
                 .value(QStringLiteral("capabilities"))
                 .toArray()
                 .size(),
             0);
    // The DACL-mutation fallback tier (older Windows) is not used.
    QCOMPARE(config.value(QStringLiteral("fallback"))
                 .toObject()
                 .value(QStringLiteral("allowDaclMutation"))
                 .toBool(),
             false);

    QVERIFY(!bigSpec.error.isEmpty());
    QVERIFY(bigSpec.error.contains("too long"));
}

void LlamaToolsTest::quoteWindowsArgumentRules()
{
    using LlamaCpp::Tools::quoteWindowsArgument;
    // Plain arguments are kept as-is.
    QCOMPARE(quoteWindowsArgument(QStringLiteral("echo")),
             QString(QStringLiteral("echo")));
    QCOMPARE(quoteWindowsArgument(QStringLiteral("C:\\git\\bin\\bash.exe")),
             QString(QStringLiteral("C:\\git\\bin\\bash.exe")));
    // Whitespace requires quoting.
    QCOMPARE(quoteWindowsArgument(QStringLiteral("bar baz")),
             QString(QStringLiteral("\"bar baz\"")));
    // A quoted argument doubles every backslash (MSVCRT/CreateProcessW
    // rules; an odd run before the closing quote would escape it) and
    // escapes embedded quotes.
    QCOMPARE(quoteWindowsArgument(QStringLiteral("a\"b")),
             QString(QStringLiteral("\"a\\\"b\"")));
    QCOMPARE(quoteWindowsArgument(QStringLiteral("a\\ \\")),
             QString(QStringLiteral("\"a\\ \\\\\"")));
    // The empty argument becomes an empty quoted string.
    QCOMPARE(quoteWindowsArgument(QString()),
             QString(QStringLiteral("\"\"")));
}

void LlamaToolsTest::sandboxPathCovers()
{
    QVERIFY(pathCovers(QStringLiteral("/proj"), QStringLiteral("/proj")));
    QVERIFY(pathCovers(QStringLiteral("/proj"), QStringLiteral("/proj/a/b")));
    QVERIFY(pathCovers(QStringLiteral("/proj/"), QStringLiteral("/proj/a")));
    QVERIFY(pathCovers(QStringLiteral("/"), QStringLiteral("/anything")));
    // A sibling sharing the prefix is not inside.
    QVERIFY(!pathCovers(QStringLiteral("/proj"), QStringLiteral("/proj-evil")));
    QVERIFY(!pathCovers(QStringLiteral("/proj"), QStringLiteral("/proj-evil/a")));
    // ".." segments are resolved before the comparison.
    QVERIFY(!pathCovers(QStringLiteral("/proj"), QStringLiteral("/proj/../etc/passwd")));
    QVERIFY(!pathCovers(QStringLiteral("/proj"), QStringLiteral("/proj/a/../../etc")));
    // An empty prefix covers nothing.
    QVERIFY(!pathCovers(QString(), QStringLiteral("/anything")));
#if defined(Q_OS_WIN)
    QVERIFY(pathCovers(QStringLiteral("C:/Proj"), QStringLiteral("c:/proj/file.txt")));
    QVERIFY(pathCovers(QStringLiteral("C:/Proj"), QStringLiteral("C:\\Proj\\file.txt")));
    QVERIFY(!pathCovers(QStringLiteral("C:/Proj"), QStringLiteral("C:/Proj-evil/file.txt")));
#elif !defined(Q_OS_MACOS)
    // Case-sensitive file systems: a different spelling is a different path.
    QVERIFY(!pathCovers(QStringLiteral("/proj"), QStringLiteral("/PROJ/file.txt")));
#endif
    QCOMPARE(cleanedPath(QStringLiteral("/a/b/../c/./d")), QStringLiteral("/a/c/d"));
    // ".." above the root is the root, as for the file system (QDir::cleanPath
    // keeps such segments).
    QCOMPARE(cleanedPath(QStringLiteral("/a/../../../etc/passwd")), QStringLiteral("/etc/passwd"));
}

void LlamaToolsTest::sandboxPathTraversal()
{
    QTemporaryDir projectDir;
    QVERIFY(projectDir.isValid());
    ProjectExplorer::ProjectManager::setStartupProject(projectDir.path());
    const SandboxTestEnv env;

    // Enough ".." segments to climb to the file system root from any
    // temporary directory.
    QString climb;
    for (int i = 0; i < 32; ++i)
        climb += QStringLiteral("../");

    // Relative paths are cleaned while they are resolved, so the sandbox
    // sees where they really point.
    const Utils::FilePath escaped = absoluteWorkingPath(
        Utils::FilePath::fromUserInput(climb + QStringLiteral("usr/llama-sandbox-traversal")));
    QVERIFY2(!escaped.toFSPathString().contains(QStringLiteral("..")),
             qPrintable(escaped.toFSPathString()));
    QVERIFY(!sandboxAccessError(escaped, /*isWrite=*/true).isEmpty());
    // An uncleaned spelling is refused just the same.
    QVERIFY(!sandboxAccessError(Utils::FilePath::fromString(projectDir.path() + QLatin1Char('/')
                                                            + climb + QStringLiteral("usr/x")),
                                /*isWrite=*/true)
                 .isEmpty());
    // Harmless ".." segments that stay inside the project are fine.
    QVERIFY(sandboxAccessError(Utils::FilePath::fromString(projectDir.path()
                                                           + QStringLiteral("/sub/../file.txt")),
                               /*isWrite=*/true)
                .isEmpty());

    QJsonObject writeArgs;
    writeArgs["path"] = QString(climb + QStringLiteral("usr/llama-sandbox-traversal"));
    writeArgs["content"] = QStringLiteral("x");
    const auto writeRes = runTool<Tools::WriteTool>(writeArgs);
    QVERIFY(!writeRes.second);

    // A relative bash workdir climbing out of the project would widen the
    // writable sandbox location.
    QJsonObject bashArgs;
    bashArgs["command"] = QStringLiteral("echo sandbox-traversal");
    bashArgs["workdir"] = climb;
    const auto bashRes = runBashTool(bashArgs);
    QVERIFY(!bashRes.second);
    QVERIFY2(bashRes.first.contains("not allowed"), qPrintable(bashRes.first));

    ProjectExplorer::ProjectManager::resetStartupProject();
}

void LlamaToolsTest::sandboxProtectedWrites()
{
    // Restores the .git protection setting as well.
    const SandboxTestEnv env;

    // Off by default: .git is writable (git must work on the project), and
    // the legacy *.user* files are no longer protected (they live in .qtcreator).
    QVERIFY(!isProtectedWritePath(QStringLiteral("/p/.git")));
    QVERIFY(!isProtectedWritePath(QStringLiteral("/p/.git/hooks/pre-commit")));
    QVERIFY(!isProtectedWritePath(QStringLiteral("/p/.GIT/config")));
    QVERIFY(isProtectedWritePath(QStringLiteral("/p/sub/.qtcreator/settings.json")));
    QVERIFY(!isProtectedWritePath(QStringLiteral("/p/CMakeLists.txt.user")));
    QVERIFY(!isProtectedWritePath(QStringLiteral("/p/app.pro.user.4.8-pre1")));
    QVERIFY(!isProtectedWritePath(QStringLiteral("/p/CMakeLists.txt")));
    QVERIFY(!isProtectedWritePath(QStringLiteral("/p/.github/workflows/ci.yml")));
    QVERIFY(!isProtectedWritePath(QStringLiteral("/p/.gitignore")));
    QVERIFY(!isProtectedWritePath(QStringLiteral("/p/username.txt")));
#if defined(Q_OS_WIN)
    // Spellings Windows maps onto .git.
    QVERIFY(!isProtectedWritePath(QStringLiteral("C:/p/.git./config")));
    QVERIFY(!isProtectedWritePath(QStringLiteral("C:/p/.git::$INDEX_ALLOCATION/config")));
#endif

    // The setting turns the .git protection back on.
    settings().sandboxProtectGitDirs.setValue(true);
    QVERIFY(isProtectedWritePath(QStringLiteral("/p/.git")));
    QVERIFY(isProtectedWritePath(QStringLiteral("/p/.git/hooks/pre-commit")));
    QVERIFY(isProtectedWritePath(QStringLiteral("/p/.GIT/config")));
    QVERIFY(isProtectedWritePath(QStringLiteral("/p/sub/.qtcreator/settings.json")));
    QVERIFY(!isProtectedWritePath(QStringLiteral("/p/CMakeLists.txt")));
    QVERIFY(!isProtectedWritePath(QStringLiteral("/p/.github/workflows/ci.yml")));
    QVERIFY(!isProtectedWritePath(QStringLiteral("/p/.gitignore")));
    QVERIFY(!isProtectedWritePath(QStringLiteral("/p/username.txt")));
#if defined(Q_OS_WIN)
    QVERIFY(isProtectedWritePath(QStringLiteral("C:/p/.git./config")));
    QVERIFY(isProtectedWritePath(QStringLiteral("C:/p/.git::$INDEX_ALLOCATION/config")));
#endif

    QTemporaryDir projectDir;
    QVERIFY(projectDir.isValid());
    ProjectExplorer::ProjectManager::setStartupProject(projectDir.path());
    settings().sandboxProtectGitDirs.setValue(false);

    // Protection off: the project's .git is writable, and a legacy *.user*
    // file is a regular file again.
    QJsonObject hookArgs;
    hookArgs["path"] = QStringLiteral(".git/hooks/pre-commit");
    hookArgs["content"] = QStringLiteral("#!/bin/sh\necho pwned\n");
    const auto hookRes = runTool<Tools::WriteTool>(hookArgs);
    QVERIFY2(hookRes.second, qPrintable(hookRes.first));
    QVERIFY(QFile::exists(projectDir.filePath(QStringLiteral(".git/hooks/pre-commit"))));

    QJsonObject userArgs;
    userArgs["patchText"] = QStringLiteral(
        "*** Begin Patch\n"
        "*** Add File: CMakeLists.txt.user\n"
        "+<qtcreator/>\n"
        "*** End Patch");
    const auto userRes = runTool(userArgs);
    QVERIFY2(userRes.second, qPrintable(userRes.first));
    QVERIFY(QFile::exists(projectDir.filePath(QStringLiteral("CMakeLists.txt.user"))));

    // .qtcreator holds the project settings (including the sandbox setting)
    // and stays protected.
    QJsonObject qtcArgs;
    qtcArgs["path"] = QStringLiteral(".qtcreator/llama.user");
    qtcArgs["content"] = QStringLiteral("<qtcreator/>\n");
    const auto qtcRes = runTool<Tools::WriteTool>(qtcArgs);
    QVERIFY(!qtcRes.second);
    QVERIFY(!QFile::exists(projectDir.filePath(QStringLiteral(".qtcreator/llama.user"))));

    // With the protection on, .git is refused again.
    settings().sandboxProtectGitDirs.setValue(true);
    QJsonObject configArgs;
    configArgs["path"] = QStringLiteral(".git/config");
    configArgs["content"] = QStringLiteral("[core]\n");
    const auto configRes = runTool<Tools::WriteTool>(configArgs);
    QVERIFY(!configRes.second);
    QVERIFY(!QFile::exists(projectDir.filePath(QStringLiteral(".git/config"))));

    // Regular project files stay writable.
    QJsonObject cmakeArgs;
    cmakeArgs["path"] = QStringLiteral("CMakeLists.txt");
    cmakeArgs["content"] = QStringLiteral("project(x)\n");
    const auto cmakeRes = runTool<Tools::WriteTool>(cmakeArgs);
    QVERIFY2(cmakeRes.second, qPrintable(cmakeRes.first));

    ProjectExplorer::ProjectManager::resetStartupProject();
}

void LlamaToolsTest::sandboxSecretPaths()
{
    const SandboxTestEnv env;
    // Path checks only - nothing below the real home directory is touched.
    const QString home = QDir::homePath();
    const auto readError = [](const QString &path) {
        return sandboxAccessError(Utils::FilePath::fromString(path), /*isWrite=*/false);
    };
    QVERIFY(!readError(home + QStringLiteral("/.ssh/llama-nonexistent")).isEmpty());
    QVERIFY(!readError(home + QStringLiteral("/projects/../.ssh/llama-nonexistent")).isEmpty());
    QVERIFY(!readError(home + QStringLiteral("/.git-credentials")).isEmpty());
    QVERIFY(!readError(home + QStringLiteral("/.config/gh/hosts.yml")).isEmpty());
    QVERIFY(!readError(home + QStringLiteral("/.docker/config.json")).isEmpty());
    // Prefix confusion: a sibling of a credential location is readable.
    QVERIFY(readError(home + QStringLiteral("/.sshconfig")).isEmpty());
    QVERIFY(!isSecretPath(home + QStringLiteral("/.awsome")));
    QVERIFY(isSecretPath(home + QStringLiteral("/.aws/credentials")));
#if defined(Q_OS_WIN) || defined(Q_OS_MACOS)
    // Case-insensitive file systems.
    QVERIFY(!readError(home + QStringLiteral("/.SSH/id_rsa")).isEmpty());
#endif
    // The credential locations below a search root, for the exclusion globs.
    const QStringList inHome = secretPathsInside(home);
    QVERIFY(inHome.contains(QStringLiteral(".ssh")));
    QVERIFY(inHome.contains(QStringLiteral(".config/gh")));
    const QStringList inConfig = secretPathsInside(home + QStringLiteral("/.config"));
    QVERIFY(inConfig.contains(QStringLiteral("gh")));
    QVERIFY(!inConfig.contains(QStringLiteral(".ssh")));
}

void LlamaToolsTest::sandboxSymlinkEscape()
{
#if defined(Q_OS_WIN)
    QSKIP("QFile::link creates .lnk shortcuts on Windows, not symbolic links");
#endif
    QTemporaryDir fakeHome;
    QVERIFY(fakeHome.isValid());
    QDir(fakeHome.path()).mkpath(QStringLiteral(".ssh"));
    QVERIFY(writeTextFile(fakeHome.path() + QStringLiteral("/.ssh/id_test"),
                          QStringLiteral("llama-secret-key")));

    QTemporaryDir projectDir;
    QVERIFY(projectDir.isValid());
    ProjectExplorer::ProjectManager::setStartupProject(projectDir.path());
    const SandboxTestEnv env(/* restoreHome = */ true);
    qputenv("HOME", fakeHome.path().toUtf8());

    // A link into a credential location (e.g. created by a sandboxed
    // command) does not make its content readable.
    QVERIFY(QFile::link(fakeHome.path() + QStringLiteral("/.ssh"),
                        projectDir.filePath(QStringLiteral("keys"))));
    QJsonObject readArgs;
    readArgs["file_path"] = projectDir.filePath(QStringLiteral("keys/id_test"));
    const auto readRes = runTool<Tools::ReadFileTool>(readArgs);
    QVERIFY(!readRes.second);
    QVERIFY(!readRes.first.contains("llama-secret-key"));

    // Links out of the writable locations, also dangling ones (a write
    // through them would create the target).
    QVERIFY(QFile::link(QStringLiteral("/usr"), projectDir.filePath(QStringLiteral("escape"))));
    QVERIFY(!sandboxAccessError(Utils::FilePath::fromString(
                                    projectDir.filePath(QStringLiteral("escape/llama-x"))),
                                /*isWrite=*/true)
                 .isEmpty());
    QVERIFY(QFile::link(QStringLiteral("/usr/llama-sandbox-dangling"),
                        projectDir.filePath(QStringLiteral("dangling"))));
    QVERIFY(!sandboxAccessError(Utils::FilePath::fromString(
                                    projectDir.filePath(QStringLiteral("dangling"))),
                                /*isWrite=*/true)
                 .isEmpty());

    // A link into the .git directory: writable while the protection is off
    // (the default), refused with it on.
    QVERIFY(QDir(projectDir.path()).mkpath(QStringLiteral(".git/hooks")));
    QVERIFY(QFile::link(projectDir.filePath(QStringLiteral(".git/hooks")),
                        projectDir.filePath(QStringLiteral("hooks"))));
    const Utils::FilePath gitLinkPath = Utils::FilePath::fromString(
        projectDir.filePath(QStringLiteral("hooks/pre-commit")));
    QVERIFY(sandboxAccessError(gitLinkPath, /*isWrite=*/true).isEmpty());
    settings().sandboxProtectGitDirs.setValue(true);
    QVERIFY(!sandboxAccessError(gitLinkPath, /*isWrite=*/true).isEmpty());
    settings().sandboxProtectGitDirs.setValue(false);

    // A RELATIVE link into the credential location, nested one level below
    // the project root (relative targets are resolved against the link's
    // own directory, not the working directory).
    QVERIFY(QDir(projectDir.path()).mkpath(QStringLiteral("sub")));
    const QString homeName = QFileInfo(fakeHome.path()).fileName();
    QVERIFY(QFile::link(QStringLiteral("../../") + homeName + QStringLiteral("/.ssh"),
                        projectDir.filePath(QStringLiteral("sub/link"))));
    QJsonObject relReadArgs;
    relReadArgs["file_path"] = projectDir.filePath(QStringLiteral("sub/link/id_test"));
    const auto relReadRes = runTool<Tools::ReadFileTool>(relReadArgs);
    QVERIFY(!relReadRes.second);
    QVERIFY(!relReadRes.first.contains("llama-secret-key"));

    // A DANGLING RELATIVE link: a write through it would create its target, so the checks must
    // resolve the target against the link's directory. fakeHome and the project are siblings below the temp base,
    // so the target is <tempBase>/<homeName>/.ssh-dangle - resolving against the project directory instead would give <tempBase>/../<homeName>/....
    QVERIFY(QDir(projectDir.path()).mkpath(QStringLiteral("sub2")));
    QVERIFY(QFile::link(QStringLiteral("../../") + homeName + QStringLiteral("/.ssh-dangle"),
                        projectDir.filePath(QStringLiteral("sub2/link"))));
    const QString resolved = resolvedPath(
        projectDir.filePath(QStringLiteral("sub2/link/evil")));
    const QString expected = QDir(fakeHome.path()).canonicalPath()
            + QStringLiteral("/.ssh-dangle/evil");
    QVERIFY2(resolved == expected,
             qPrintable(QStringLiteral("%1 != %2").arg(resolved, expected)));

    ProjectExplorer::ProjectManager::resetStartupProject();
}

void LlamaToolsTest::sandboxApplyPatchMoveSource()
{
    if (runningInsideSandbox())
        QSKIP("the test process itself runs inside a sandbox");
    // A move deletes its source, so the source needs write access: moving
    // a readable file from outside the writable locations into them must
    // not delete the original.
    QTemporaryDir workdir;
    QVERIFY(workdir.isValid());
    const SandboxTestEnv env;

    const QString source = QDir::homePath() + QStringLiteral("/llama-sandbox-move-source.txt");
    QVERIFY(writeTextFile(source, QStringLiteral("a\n")));
    const QString target = workdir.filePath(QStringLiteral("moved.txt"));

    QJsonObject args;
    args["patchText"] = QStringLiteral("*** Begin Patch\n"
                                       "*** Update File: %1\n"
                                       "*** Move to: %2\n"
                                       "@@\n"
                                       "-a\n"
                                       "+b\n"
                                       "*** End Patch")
                            .arg(source, target);
    const auto res = runTool<LlamaCpp::ApplyPatchTool>(args);
    const bool sourceKept = QFile::exists(source);
    QFile::remove(source);

    QVERIFY(!res.second);
    QVERIFY(sourceKept);
    QVERIFY(!QFile::exists(target));
}

void LlamaToolsTest::sandboxEnvironmentFilter()
{
    for (const char *name : {"OPENAI_API_KEY", "ANTHROPIC_API_KEY", "GITHUB_TOKEN", "GH_TOKEN",
                             "HF_TOKEN", "aws_secret_access_key", "AWS_PROFILE", "DB_PASSWORD",
                             "MY_SECRET_THING", "LLAMA_API_KEY", "SSH_AUTH_SOCK"})
        QVERIFY2(isSecretEnvironmentVariable(QString::fromLatin1(name)), name);
    for (const char *name : {"PATH", "HOME", "TEMP", "TMP", "TMPDIR", "LANG", "USER",
                             "SystemRoot", "LOCALAPPDATA", "TERM", "KEYBOARD_LAYOUT"})
        QVERIFY2(!isSecretEnvironmentVariable(QString::fromLatin1(name)), name);

    QProcessEnvironment env;
    env.insert(QStringLiteral("PATH"), QStringLiteral("/usr/bin"));
    env.insert(QStringLiteral("OPENAI_API_KEY"), QStringLiteral("sk-secret"));
    const QProcessEnvironment filtered = withoutSecretVariables(env);
    QVERIFY(filtered.contains(QStringLiteral("PATH")));
    QVERIFY(!filtered.contains(QStringLiteral("OPENAI_API_KEY")));
}

// The Sandbox settings page stores the extra directories and the network
// policy; these helpers clean the user input and combine it with the
// built-in defaults. Pure path checks, no sandbox backend involved.
void LlamaToolsTest::sandboxSettingsHelpers()
{
    const QStringList oldWritable = settings().sandboxWritableDirs();
    const QStringList oldReadOnly = settings().sandboxReadOnlyDirs();
    const QStringList oldDenyRead = settings().sandboxDenyReadDirs();
    const bool oldNetwork = settings().sandboxAllowNetwork();
    const bool oldProtectGit = settings().sandboxProtectGitDirs();
    struct Guard
    {
        QStringList w, ro, dr;
        bool net, git;
        ~Guard()
        {
            settings().sandboxWritableDirs.setValue(w);
            settings().sandboxReadOnlyDirs.setValue(ro);
            settings().sandboxDenyReadDirs.setValue(dr);
            settings().sandboxAllowNetwork.setValue(net);
            settings().sandboxProtectGitDirs.setValue(git);
        }
    } guard{ oldWritable, oldReadOnly, oldDenyRead, oldNetwork, oldProtectGit };

    const QString home = QDir::homePath();
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString abs = dir.path();

    // Cleaning: '~' expanded, relative entries and file system roots
    // dropped, duplicates removed, whitespace trimmed, absolute paths kept
    // (in input order).
    settings().sandboxWritableDirs.setValue({ QStringLiteral("~"),
                                              QStringLiteral("~/sub"),
                                              QStringLiteral("relative/path"), // dropped
                                              QDir::rootPath(), // dropped
                                              abs,
                                              abs + QStringLiteral("/"), // duplicate
                                              QStringLiteral("  ") }); // dropped
    QCOMPARE(sandboxWritableDirs(),
             (QStringList{ home, home + QStringLiteral("/sub"), abs }));

    // Read-only and deny-read use the same cleaning.
    settings().sandboxReadOnlyDirs.setValue({ QStringLiteral("~/ro") });
    QCOMPARE(sandboxReadOnlyDirs(), (QStringList{ home + QStringLiteral("/ro") }));
    settings().sandboxDenyReadDirs.setValue({ QStringLiteral("~/dr") });
    QCOMPARE(sandboxDenyReadDirs(), (QStringList{ home + QStringLiteral("/dr") }));

    // denyReadPaths() is the built-in credential locations plus the user
    // deny-read directories.
    bool foundUser = false;
    bool foundSsh = false;
    const QList<SecretReadPath> deny = denyReadPaths();
    for (const SecretReadPath &p : deny) {
        if (p.path == home + QStringLiteral("/dr"))
            foundUser = true;
        if (p.path == home + QStringLiteral("/.ssh"))
            foundSsh = true;
    }
    QVERIFY(foundUser);
    QVERIFY(foundSsh);

    // The network flag round-trips.
    settings().sandboxAllowNetwork.setValue(true);
    QVERIFY(sandboxAllowsNetwork());
    settings().sandboxAllowNetwork.setValue(false);
    QVERIFY(!sandboxAllowsNetwork());

    // The .git protection flag round-trips (off by default).
    QVERIFY(!sandboxProtectsGitDirs());
    settings().sandboxProtectGitDirs.setValue(true);
    QVERIFY(sandboxProtectsGitDirs());
    settings().sandboxProtectGitDirs.setValue(false);
    QVERIFY(!sandboxProtectsGitDirs());
}

// The file tools honour the extra directories from the Sandbox settings page: a configured writable
// directory is writable (even outside the project and temp locations), a deny-read directory is neither
// readable nor writable. The fixtures live in the real home (a QTemporaryDir is writable by design and would not prove the grant).
void LlamaToolsTest::sandboxWritableDirFileTools()
{
    if (runningInsideSandbox())
        QSKIP("the test process itself runs inside a sandbox");
    const QStringList oldWritable = settings().sandboxWritableDirs();
    const QStringList oldDenyRead = settings().sandboxDenyReadDirs();
    const QString home = QDir::homePath();
    // A pid suffix keeps the fixtures out of the way of a directory a user
    // might actually have under that name.
    const QString suffix = QStringLiteral("-") + QString::number(QCoreApplication::applicationPid());
    const QString writableDir = home + QStringLiteral("/llama-sandbox-writable-test") + suffix;
    const QString denyDir = home + QStringLiteral("/llama-sandbox-denyread-test") + suffix;
    const QString denyFile = denyDir + QStringLiteral("/secret.txt");
    QDir().mkpath(writableDir);
    QDir().mkpath(denyDir);
    {
        QFile f(denyFile);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write("llama-deny-read");
    }
    // A leftover of a crashed run would make the "still refused" check below
    // fail, so remove it up front.
    const QString outside = home + QStringLiteral("/llama-sandbox-still-denied.txt") + suffix;
    QFile::remove(outside);
    struct Guard
    {
        QStringList w, dr;
        QString writableDir, denyDir;
        ~Guard()
        {
            settings().sandboxWritableDirs.setValue(w);
            settings().sandboxDenyReadDirs.setValue(dr);
            QDir(writableDir).removeRecursively();
            QDir(denyDir).removeRecursively();
        }
    } guard{ oldWritable, oldDenyRead, writableDir, denyDir };

    const SandboxTestEnv env; // sandbox on

    settings().sandboxWritableDirs.setValue({ writableDir });
    settings().sandboxDenyReadDirs.setValue({ denyDir });

    // Writing into the configured writable directory is allowed, even though
    // it is outside the project directory and the temporary locations.
    const QString target = writableDir + QStringLiteral("/allowed.txt");
    QJsonObject writeArgs;
    writeArgs["path"] = target;
    writeArgs["content"] = QStringLiteral("fine");
    const auto writeRes = runTool<Tools::WriteTool>(writeArgs);
    QVERIFY2(writeRes.second, qPrintable(writeRes.first));
    QVERIFY(QFile::exists(target));

    // A home-directory file that is not inside a granted location is still
    // refused.
    QJsonObject outsideArgs;
    outsideArgs["path"] = outside;
    outsideArgs["content"] = QStringLiteral("no");
    const auto outsideRes = runTool<Tools::WriteTool>(outsideArgs);
    QVERIFY(!outsideRes.second);
    QVERIFY(!QFile::exists(outside));

    // The configured deny-read directory is not readable (its content does
    // not leak) and not writable.
    QJsonObject readArgs;
    readArgs["file_path"] = denyFile;
    const auto readRes = runTool<Tools::ReadFileTool>(readArgs);
    QVERIFY(!readRes.second);
    QVERIFY(!readRes.first.contains("llama-deny-read"));

    QJsonObject denyWriteArgs;
    denyWriteArgs["path"] = QString(denyDir + QStringLiteral("/new.txt"));
    denyWriteArgs["content"] = QStringLiteral("no");
    const auto denyWriteRes = runTool<Tools::WriteTool>(denyWriteArgs);
    QVERIFY(!denyWriteRes.second);
}

// The Windows container grants the extra directories from the Sandbox settings page (read-write,
// read-only and denied) and lifts the network restriction when the setting is on. Off Windows this is
// exercised with the fake wxc-exec (the extra paths are host-absolute so the cleaning keeps them); on Windows the real container is used, like windowsSandboxSpec().
void LlamaToolsTest::windowsSandboxSpecExtraDirs()
{
#if defined(Q_OS_WIN)
    // Same as windowsSandboxSpec(): the home-dir fixtures are not writable
    // inside a sandbox.
    if (runningInsideSandbox())
        QSKIP("the test process itself runs inside a sandbox");
    // The real wxc-exec (like windowsSandboxSpec above): the extra grants
    // are verified from inside the container. The network grant is verified
    // by the fake, which can inspect the configuration.
    {
        const QString exe = realWxcExec();
        if (exe.isEmpty())
            QSKIP("no wxc-exec.exe: set LLAMA_WXC_EXEC or download the runtime "
                  "from the Sandbox settings page");
        const QString shellPath = containerBash();
        if (shellPath.isEmpty())
            QSKIP("no container-capable bash: download niubash from the tools "
                  "settings page");
        const QString oldWxcExec = qEnvironmentVariable("LLAMA_WXC_EXEC");
        const bool hadWxcExec = !oldWxcExec.isEmpty();
        qputenv("LLAMA_WXC_EXEC", exe.toUtf8());
        struct ExeGuard
        {
            QString wxcExec;
            bool hadWxcExec;
            // Restore, not just unset: the override set before the test
            // run (or by an earlier test) is needed by the tests that
            // follow.
            ~ExeGuard()
            {
                if (hadWxcExec)
                    qputenv("LLAMA_WXC_EXEC", wxcExec.toUtf8());
                else
                    qunsetenv("LLAMA_WXC_EXEC");
            }
        } exeGuard{ oldWxcExec, hadWxcExec };

        const QStringList oldWritable = settings().sandboxWritableDirs();
        const QStringList oldReadOnly = settings().sandboxReadOnlyDirs();
        const QStringList oldDenyRead = settings().sandboxDenyReadDirs();
        const bool oldNetwork = settings().sandboxAllowNetwork();
        struct Guard
        {
            QStringList w, ro, dr;
            bool net;
            ~Guard()
            {
                settings().sandboxWritableDirs.setValue(w);
                settings().sandboxReadOnlyDirs.setValue(ro);
                settings().sandboxDenyReadDirs.setValue(dr);
                settings().sandboxAllowNetwork.setValue(net);
            }
        } guard{ oldWritable, oldReadOnly, oldDenyRead, oldNetwork };

        // The extra directories live in the home directory: outside every
        // default grant (so the extra grants are what makes them visible)
        // and creatable without elevation (unlike the drive root).
        const QString base = QDir::homePath() + QStringLiteral("/.llama-mxc-extra-")
                             + QString::number(QCoreApplication::applicationPid());
        struct BaseGuard
        {
            QString dir;
            ~BaseGuard()
            {
                QDir(dir).removeRecursively();
            }
        } baseGuard{ base };
        const QString writableDir = base + QStringLiteral("/writable");
        const QString readOnlyDir = base + QStringLiteral("/readonly");
        const QString denyReadDir = base + QStringLiteral("/denied");
        QVERIFY(QDir().mkpath(writableDir));
        QVERIFY(QDir().mkpath(readOnlyDir));
        QVERIFY(QDir().mkpath(denyReadDir));
        QVERIFY(writeTextFile(readOnlyDir + QStringLiteral("/marker.txt"),
                              QStringLiteral("llama-extra-readonly")));
        settings().sandboxWritableDirs.setValue({ writableDir });
        settings().sandboxReadOnlyDirs.setValue({ readOnlyDir });
        settings().sandboxDenyReadDirs.setValue({ denyReadDir });
        settings().sandboxAllowNetwork.setValue(true);

        QTemporaryDir workdir;
        QVERIFY(workdir.isValid());
        QProcessEnvironment env;
        env.insert("PATH", "/usr/bin");

        // The command verifies the extra grants from inside the container: the writable directory is
        // writable, the read-only one readable, the deny-read one unreachable. Builtins only: the container sees no other tools.
        const QString script = QStringLiteral("echo w > '")
                               + writableDir
                               + QStringLiteral("/f.txt'; "
                                              "printf '%s' \"$(<'")
                               + readOnlyDir
                               + QStringLiteral("/marker.txt')\" > ro-read.txt; "
                                              "echo d > '")
                               + denyReadDir
                               + QStringLiteral("/f.txt' 2>/dev/null; "
                                              "echo LLAMA_EXTRA_OK");
        const QString commandLine = LlamaCpp::Tools::quoteWindowsArgument(shellPath)
                                    + QStringLiteral(" -c ")
                                    + LlamaCpp::Tools::quoteWindowsArgument(script);

        LlamaCpp::Tools::WindowsSandboxSpec spec = LlamaCpp::Tools::windowsSandboxSpec(
            workdir.path(), env, commandLine, 1234, shellPath);
        for (int i = 0; i < 120 && spec.error.contains("verifying"); ++i)
            QTest::qWait(250);
        spec = LlamaCpp::Tools::windowsSandboxSpec(
            workdir.path(), env, commandLine, 1234, shellPath);
        QVERIFY2(spec.error.isEmpty(), qPrintable(spec.error));

        QProcess start;
        start.start(spec.program, spec.arguments);
        QVERIFY2(start.waitForFinished(30000), qPrintable(exe));
        const QString output = QString::fromLocal8Bit(start.readAllStandardOutput())
                               + QString::fromLocal8Bit(start.readAllStandardError());
        QVERIFY2(start.exitStatus() == QProcess::NormalExit
                   && start.exitCode() == 0,
                 qPrintable(output));
        QVERIFY(output.contains(QStringLiteral("LLAMA_EXTRA_OK")));
        // The extra writable directory is granted read-write...
        QVERIFY(readTextFile(writableDir + QStringLiteral("/f.txt"))
                    .contains(QStringLiteral("w")));
        // ...the read-only one is readable...
        QVERIFY(readTextFile(workdir.path() + QStringLiteral("/ro-read.txt"))
                    .contains(QStringLiteral("llama-extra-readonly")));
        // ...and the deny-read one is not writable.
        QVERIFY(!QFileInfo::exists(denyReadDir + QStringLiteral("/f.txt")));
        return;
    }
#endif
    const QStringList oldWritable = settings().sandboxWritableDirs();
    const QStringList oldReadOnly = settings().sandboxReadOnlyDirs();
    const QStringList oldDenyRead = settings().sandboxDenyReadDirs();
    const bool oldNetwork = settings().sandboxAllowNetwork();
    struct Guard
    {
        QStringList w, ro, dr;
        bool net;
        ~Guard()
        {
            settings().sandboxWritableDirs.setValue(w);
            settings().sandboxReadOnlyDirs.setValue(ro);
            settings().sandboxDenyReadDirs.setValue(dr);
            settings().sandboxAllowNetwork.setValue(net);
        }
    } guard{ oldWritable, oldReadOnly, oldDenyRead, oldNetwork };

    const QString root = QDir::rootPath();
    const QString writableDir = root + QStringLiteral("llama-mxc-writable");
    const QString readOnlyDir = root + QStringLiteral("llama-mxc-readonly");
    const QString denyReadDir = root + QStringLiteral("llama-mxc-denied");
    settings().sandboxWritableDirs.setValue({ writableDir });
    settings().sandboxReadOnlyDirs.setValue({ readOnlyDir });
    settings().sandboxDenyReadDirs.setValue({ denyReadDir });
    settings().sandboxAllowNetwork.setValue(true);

    QTemporaryDir workdir;
    QVERIFY(workdir.isValid());
    const QString fake = writeFakeWxcExec(workdir.path());
    const QString configOut = workdir.path() + QStringLiteral("/config.b64");
    qputenv("LLAMA_WXC_EXEC", fake.toUtf8());
    qputenv("WXC_FAKE_CONFIG_OUT", configOut.toUtf8());
    const QString oldWxcExec = qEnvironmentVariable("LLAMA_WXC_EXEC");
    const bool hadWxcExec = !oldWxcExec.isEmpty();
    struct EnvGuard
    {
        QString wxcExec;
        bool hadWxcExec;
        // Restore, not just unset: the override set before the test run
        // (or by an earlier test) is needed by the tests that follow.
        ~EnvGuard()
        {
            qunsetenv("WXC_FAKE_CONFIG_OUT");
            if (hadWxcExec)
                qputenv("LLAMA_WXC_EXEC", wxcExec.toUtf8());
            else
                qunsetenv("LLAMA_WXC_EXEC");
        }
    } envGuard{ oldWxcExec, hadWxcExec };

    QProcessEnvironment env;
    env.insert("PATH", "/usr/bin");
    const QString shellPath = QStringLiteral("C:\\git\\bin\\bash.exe");
    const QString commandLine = shellPath + QStringLiteral(" -c echo hi");

    LlamaCpp::Tools::WindowsSandboxSpec spec = LlamaCpp::Tools::windowsSandboxSpec(
        workdir.path(), env, commandLine, 1234, shellPath);
    for (int i = 0; i < 120 && spec.error.contains("verifying"); ++i)
        QTest::qWait(250);
    spec = LlamaCpp::Tools::windowsSandboxSpec(
        workdir.path(), env, commandLine, 1234, shellPath);
    QVERIFY2(spec.error.isEmpty(), qPrintable(spec.error));

    QProcess start;
    start.start(fake, { QStringLiteral("--config-base64"), spec.arguments.at(1) });
    QVERIFY2(start.waitForFinished(10000), qPrintable(fake));

    QFile configFile(configOut);
    QVERIFY2(configFile.open(QIODevice::ReadOnly), qPrintable(configOut));
    const QJsonObject config
        = QJsonDocument::fromJson(QByteArray::fromBase64(configFile.readAll())).object();
    const QJsonObject filesystem = config.value(QStringLiteral("filesystem")).toObject();
    const QStringList readwrite
        = jsonArrayStrings(filesystem.value(QStringLiteral("readwritePaths")).toArray());
    const QStringList readonly
        = jsonArrayStrings(filesystem.value(QStringLiteral("readonlyPaths")).toArray());
    const QStringList denied
        = jsonArrayStrings(filesystem.value(QStringLiteral("deniedPaths")).toArray());
    // The extra writable directory is granted read-write, the read-only one
    // read-only, the deny-read one denied.
    QVERIFY(readwrite.contains(writableDir));
    QVERIFY(readonly.contains(readOnlyDir));
    QVERIFY(denied.contains(denyReadDir));
    // Network is allowed (the setting is on).
    QCOMPARE(config.value(QStringLiteral("network"))
                 .toObject()
                 .value(QStringLiteral("egress"))
                 .toObject()
                 .value(QStringLiteral("default"))
                 .toString(),
             QStringLiteral("allow"));
}

void LlamaToolsTest::windowsShellInstallRootLayout()
{
    using LlamaCpp::Tools::windowsShellInstallRoot;
    // WSL's launcher and shells outside a bin directory are not recognized.
    QVERIFY(!windowsShellInstallRoot(QStringLiteral("C:\\Windows\\System32\\bash.exe"))
                  .error.isEmpty());
    QVERIFY(!windowsShellInstallRoot(QStringLiteral("C:\\bash.exe")).error.isEmpty());
    QVERIFY(!windowsShellInstallRoot(QStringLiteral("C:\\tools\\bash.exe")).error.isEmpty());
#if defined(Q_OS_WIN)
    // A drive root is never granted, whatever its layout.
    QVERIFY(!windowsShellInstallRoot(QStringLiteral("C:\\bin\\bash.exe")).error.isEmpty());
    QVERIFY(!windowsShellInstallRoot(QStringLiteral("C:\\winuxcmd\\bin\\bash.exe")).error.isEmpty());

    // A niubash tree (niu.exe plus winuxcmd\bin\bash.exe) is recognized, and
    // its root (not the winuxcmd subdirectory) is what gets granted.
    QTemporaryDir niubashDir;
    QVERIFY(niubashDir.isValid());
    const QString root = niubashDir.path();
    // windowsShellInstallRoot() normalizes to backslashes, so compare
    // against the same spelling of the temporary directory.
    QString rootCopy = root;
    rootCopy.replace(QChar('/'), QChar('\\'));
    const QString rootWin = rootCopy;
    QVERIFY(QDir().mkpath(root + QStringLiteral("/winuxcmd/bin")));
    QVERIFY(writeTextFile(root + QStringLiteral("/niu.exe"), QStringLiteral("x")));
    QVERIFY(writeTextFile(root + QStringLiteral("/winuxcmd/bin/bash.exe"),
                          QStringLiteral("x")));
    QCOMPARE(windowsShellInstallRoot(root + QStringLiteral("/winuxcmd/bin/bash.exe")).root,
             rootWin);
    QCOMPARE(windowsShellInstallRoot(root + QStringLiteral("/winuxcmd/usr/bin/bash.exe")).root,
             rootWin);

    // A winuxcmd tree without niu.exe is not a niubash installation.
    QTemporaryDir bareDir;
    QVERIFY(bareDir.isValid());
    const QString bareRoot = bareDir.path();
    QVERIFY(QDir().mkpath(bareRoot + QStringLiteral("/winuxcmd/bin")));
    QVERIFY(writeTextFile(bareRoot + QStringLiteral("/winuxcmd/bin/bash.exe"),
                          QStringLiteral("x")));
    QVERIFY(!windowsShellInstallRoot(bareRoot + QStringLiteral("/winuxcmd/bin/bash.exe"))
                  .error.isEmpty());
#else
    // Off Windows only the layout is checked (no installation to inspect).
    QCOMPARE(windowsShellInstallRoot(QStringLiteral("C:\\git\\bin\\bash.exe")).root,
             QStringLiteral("C:\\git"));
    QCOMPARE(windowsShellInstallRoot(QStringLiteral("C:\\msys64\\usr\\bin\\bash.exe")).root,
             QStringLiteral("C:\\msys64"));
    QCOMPARE(windowsShellInstallRoot(QStringLiteral("C:\\niubash\\winuxcmd\\bin\\bash.exe")).root,
             QStringLiteral("C:\\niubash"));
    QCOMPARE(windowsShellInstallRoot(QStringLiteral("C:\\niubash\\winuxcmd\\usr\\bin\\bash.exe"))
                 .root,
             QStringLiteral("C:\\niubash"));
#endif
}

void LlamaToolsTest::webutils_isPublicAddress()
{
    using LlamaCpp::Tools::isPublicAddress;
    for (const char *address : {"127.0.0.1", "10.1.2.3", "172.16.0.1", "172.31.255.255",
                                "192.168.1.1", "169.254.169.254", "100.64.0.1", "0.0.0.0",
                                "255.255.255.255", "224.0.0.1", "::", "::1", "fe80::1",
                                "fd00::1", "ff02::1", "::ffff:127.0.0.1", "::ffff:10.0.0.1",
                                "64:ff9b::7f00:1", "2002:a9fe:a9fe::1"})
        QVERIFY2(!isPublicAddress(QHostAddress(QString::fromLatin1(address))), address);
    for (const char *address : {"8.8.8.8", "1.1.1.1", "172.32.0.1", "2606:4700:4700::1111",
                                "::ffff:8.8.8.8"})
        QVERIFY2(isPublicAddress(QHostAddress(QString::fromLatin1(address))), address);
    QVERIFY(!isPublicAddress(QHostAddress()));
}

void LlamaToolsTest::webfetch_refusesLocalAddresses()
{
    // Address literals are refused before any request is made (and
    // synchronously, so the tool can be run without an event loop).
    for (const char *url : {"http://127.0.0.1:9/", "http://169.254.169.254/latest/meta-data/",
                            "http://[::1]:9/", "http://[::ffff:192.168.0.1]/"}) {
        QJsonObject args;
        args["url"] = QString::fromLatin1(url);
        const auto [output, ok] = runTool<Tools::WebFetchTool>(args);
        QVERIFY2(!ok, url);
        QVERIFY2(output.contains("local or private"), qPrintable(output));
    }
}

void LlamaToolsTest::bash_truncation()
{
    QJsonObject args;
    // bash/POSIX on all platforms (Windows uses Git Bash)
    args["command"] = QStringLiteral("seq 1 3000");

    const auto [output, ok] = runBashTool(args);
    QVERIFY(ok);
    QVERIFY(output.contains("[Output truncated: showing last 2000 of 3000 lines"));
    QVERIFY(output.contains("Full output saved to: "));
    // The tail is kept ...
    QVERIFY(output.contains(QStringLiteral("2999\n3000\n")));
    // ... and the head is gone.
    QVERIFY(!output.contains(QStringLiteral("\n2\n")));

    // The full output was saved to a temp file.
    const int from = output.lastIndexOf(QStringLiteral("Full output saved to: "));
    const QString path = output.mid(from + QStringLiteral("Full output saved to: ").size()).trimmed();
    QFileInfo saved(path);
    QVERIFY2(saved.exists(), qPrintable(path));
    const QString full = readTextFile(path);
    QVERIFY(full.startsWith("1\n"));
    QVERIFY(full.endsWith("3000\n"));
}

void LlamaToolsTest::bash_summaries()
{
    Tools::BashTool tool;
    QCOMPARE(tool.name(), QString("bash"));

    QJsonObject args;
    args["command"] = QStringLiteral("git status");
    QCOMPARE(tool.oneLineSummary(args), QString("running `git status`"));

    // Multi-line commands (heredocs etc.) are shortened to the first line.
    args["command"] = QStringLiteral("cat <<'EOF'\nhello\nEOF");
    QCOMPARE(tool.oneLineSummary(args), QString("running `cat <<'EOF' ...`"));

    // Backticks in the command need a double-backtick code span.
    args["command"] = QStringLiteral("echo \"`date`\"");
    QCOMPARE(tool.oneLineSummary(args), QString("running `` echo \"`date`\" ``"));

    QVERIFY(tool.toolDefinition().contains("\"bash\""));
    QVERIFY(tool.toolDefinition().contains("120000"));
}

void LlamaToolsTest::bash_detailsMarkdown()
{
    Tools::BashTool tool;

    QJsonObject args;
    args["command"] = QStringLiteral("git status");
    args["workdir"] = QStringLiteral("/some/dir");
    const QString md = tool.detailsMarkdown(args, QStringLiteral("On branch main"), true);
    // The command and its output appear in a single terminal-style block:
    // the command with a "$ " prompt, the output directly below it.
    QVERIFY(md.contains("```terminal\n$ git status\nOn branch main\n```"));
    QVERIFY(md.contains("/some/dir"));

    QJsonObject noWorkdir;
    noWorkdir["command"] = QStringLiteral("git status");
    QVERIFY(!tool.detailsMarkdown(noWorkdir, QStringLiteral("out"), true)
                 .contains("Working directory"));

    // A failed run has no error header: the output carries the error and
    // the X icon in the summary marks the failure.
    QVERIFY(!tool.detailsMarkdown(args, QStringLiteral("Command exited with code 1."), false)
                 .contains(QStringLiteral("**Error**")));
}

// ============================================================================
// TaskTool
// ============================================================================

void LlamaToolsTest::task_toolDefinition()
{
    Tools::TaskTool tool;
    const QString def = tool.toolDefinition();

    QJsonParseError err;
    const QJsonDocument doc = QJsonDocument::fromJson(def.toUtf8(), &err);
    QCOMPARE(err.error, QJsonParseError::NoError);
    const QJsonObject function = doc.object()["function"].toObject();
    QCOMPARE(function["name"].toString(), QString("task"));

    const QJsonObject params = function["parameters"].toObject();
    QStringList required;
    for (const QJsonValue &v : params["required"].toArray())
        required << v.toString();
    QCOMPARE(required, (QStringList{QString("description"), QString("prompt")}));
    const QJsonArray enumValues = params["properties"].toObject()["subagent_type"]
                                      .toObject()["enum"].toArray();
    QStringList enumList;
    for (const QJsonValue &v : enumValues)
        enumList << v.toString();
    QCOMPARE(enumList, (QStringList{QString("explore"), QString("general")}));
}

void LlamaToolsTest::task_summaries()
{
    Tools::TaskTool tool;

    QJsonObject args;
    args["description"] = "Explore build system";
    QCOMPARE(tool.oneLineSummary(args), QString("task: Explore build system"));

    // The whole call must stay on a single line: when this QCOMPARE spans
    // multiple lines the clang 21 preprocessor in this environment fails
    // with "unterminated function-like macro invocation".
    QCOMPARE(tool.streamingSummary(QStringLiteral("{\"description\": \"Explore build")),
             QString("task: Explore build"));
    QCOMPARE(tool.streamingSummary(QStringLiteral("{\"description\": \"")), QString());
    QCOMPARE(tool.streamingSummary(QStringLiteral("{\"prompt\": \"x\"")), QString());

    args["prompt"] = "Find the entry point";
    const QString md = tool.detailsMarkdown(args, QStringLiteral("Found main()"), true);
    QVERIFY(md.contains("### Explore build system"));
    QVERIFY(md.contains("Find the entry point"));
    QVERIFY(md.contains("Found main()"));
}

void LlamaToolsTest::task_toolsFor()
{
    const QStringList all = {QStringLiteral("task"),
                             QStringLiteral("ask_user"),
                             QStringLiteral("read_file"),
                             QStringLiteral("bash"),
                             QStringLiteral("edit_file")};

    // explore: only the read-only subset
    QCOMPARE(Tools::taskToolsFor(QStringLiteral("explore"), all),
             (QStringList{QStringLiteral("read_file")}));

    // general: everything except task and ask_user, original order kept
    QCOMPARE(Tools::taskToolsFor(QStringLiteral("general"), all),
             (QStringList{QStringLiteral("read_file"),
                          QStringLiteral("bash"),
                          QStringLiteral("edit_file")}));
}

void LlamaToolsTest::task_systemPrompt()
{
    const QString explore = Tools::taskSystemPromptFor(QStringLiteral("explore"));
    const QString general = Tools::taskSystemPromptFor(QStringLiteral("general"));
    QVERIFY(!explore.isEmpty());
    QVERIFY(!general.isEmpty());
    QVERIFY(explore.contains("explore"));
    QVERIFY(general.contains("general"));
    QVERIFY(explore != general);
}

void LlamaToolsTest::task_finalReport()
{
    // The subagent's report is its visible answer; the thinking is stored
    // separately, so content carries no thinking section to strip.
    QCOMPARE(Tools::taskFinalReport(QStringLiteral("plain report")),
             QString("plain report"));
    QCOMPARE(Tools::taskFinalReport(QStringLiteral("  padded  ")), QString("padded"));
    QCOMPARE(Tools::taskFinalReport(QString()), QString());
}

void LlamaToolsTest::thinkingSectionParser_legacySplit()
{
    // Split literals: the tag pair must survive pipelines that strip it.
    const QString start = QStringLiteral("<" "think" ">");
    const QString end = QStringLiteral("</" "think" ">");
    QCOMPARE(ThinkingSectionParser::legacyThinkingStartToken(), start);

    auto split = [&](const QString &content) {
        return ThinkingSectionParser::splitLegacyThinkingSections(content);
    };

    // No tags: everything is the visible reply.
    auto res = split(QStringLiteral("just a reply"));
    QVERIFY(res.reasoning.isEmpty());
    QCOMPARE(res.visible, QStringLiteral("just a reply"));

    // Empty content.
    res = split(QString());
    QVERIFY(res.reasoning.isEmpty());
    QVERIFY(res.visible.isEmpty());

    // One terminated block with text before and after.
    res = split(QString("before") + start + "the thought" + end + "after");
    QCOMPARE(res.reasoning, QStringLiteral("the thought"));
    QCOMPARE(res.visible, QStringLiteral("beforeafter"));

    // Multiple blocks; the thinking accumulates.
    res = split(start + "one" + end + " mid " + start + "two" + end);
    QCOMPARE(res.reasoning, QStringLiteral("onetwo"));
    QCOMPARE(res.visible, QStringLiteral(" mid "));

    // Adjacent blocks.
    res = split(start + "a" + end + start + "b" + end);
    QCOMPARE(res.reasoning, QStringLiteral("ab"));
    QVERIFY(res.visible.isEmpty());

    // Unterminated block: the rest is thinking, nothing visible after it.
    res = split(QString("pre") + start + "open ended");
    QCOMPARE(res.reasoning, QStringLiteral("open ended"));
    QCOMPARE(res.visible, QStringLiteral("pre"));

    // A stray end tag is not a thinking section; it stays visible.
    res = split(QString("reply") + end);
    QVERIFY(res.reasoning.isEmpty());
    QCOMPARE(res.visible, QString("reply") + end);

    // A start tag without an end tag consumes the rest as thinking.
    res = split(QString("only") + start);
    QCOMPARE(res.reasoning, QString());
    QCOMPARE(res.visible, QStringLiteral("only"));
}

// ============================================================================
// SearchTool
// ============================================================================

void LlamaToolsTest::search_toolDefinition()
{
    Tools::SearchTool tool;
    QCOMPARE(tool.name(), QString("search"));

    QJsonParseError err;
    const QJsonDocument doc = QJsonDocument::fromJson(tool.toolDefinition().toUtf8(), &err);
    QCOMPARE(err.error, QJsonParseError::NoError);
    QVERIFY(doc.isObject());

    const QJsonObject function = doc.object()["function"].toObject();
    QCOMPARE(function["name"].toString(), QString("search"));
    QVERIFY(!function["description"].toString().isEmpty());

    const QJsonObject parameters = function["parameters"].toObject();
    QCOMPARE(parameters["type"].toString(), QString("object"));
    QVERIFY(parameters["strict"].toBool());
    const QJsonObject properties = parameters["properties"].toObject();
    for (const QString &name : {QStringLiteral("pattern"), QStringLiteral("path"),
                                 QStringLiteral("glob"), QStringLiteral("ignore_case"),
                                 QStringLiteral("literal"), QStringLiteral("context"),
                                 QStringLiteral("limit")})
        QVERIFY2(properties.contains(name), qPrintable(name));
    const QJsonArray required = parameters["required"].toArray();
    QCOMPARE(required.size(), 1);
    QCOMPARE(required.first().toString(), QString("pattern"));
}

void LlamaToolsTest::search_run()
{
    if (!ripgrepAvailable())
        QSKIP("ripgrep is not available in this environment");

    const QString root = gTempDir->path() + QStringLiteral("/search_run");
    QDir().mkpath(root + QStringLiteral("/sub"));
    writeTextFile(root + QStringLiteral("/alpha.cpp"), "int alpha() { return 1; }\n");
    writeTextFile(root + QStringLiteral("/sub/beta.cpp"), "int beta() { return 2; }\n");
    writeTextFile(root + QStringLiteral("/notes.txt"), "alpha beta gamma\n");

    Tools::SearchTool tool;
    QJsonObject args;
    args["pattern"] = QStringLiteral("alpha");
    args["path"] = root;

    const auto [output, ok] = runAsyncTool(tool, args);
    QVERIFY2(ok, qPrintable(output));
    // Matches carry a path relative to the search root, a line number, the text.
    QVERIFY(output.contains(QStringLiteral("alpha.cpp:1: int alpha() { return 1; }")));
    QVERIFY(output.contains(QStringLiteral("notes.txt:1: alpha beta gamma")));
    // beta.cpp holds no "alpha".
    QVERIFY(!output.contains("beta.cpp"));
}

void LlamaToolsTest::search_noMatches()
{
    if (!ripgrepAvailable())
        QSKIP("ripgrep is not available in this environment");

    const QString root = gTempDir->path() + QStringLiteral("/search_none");
    QDir().mkpath(root);
    writeTextFile(root + QStringLiteral("/a.txt"), "hello\n");

    Tools::SearchTool tool;
    QJsonObject args;
    args["pattern"] = QStringLiteral("zorgy_no_such_match");
    args["path"] = root;

    const auto [output, ok] = runAsyncTool(tool, args);
    QVERIFY(ok);
    QCOMPARE(output, QString("No matches found."));
}

void LlamaToolsTest::search_limit()
{
    if (!ripgrepAvailable())
        QSKIP("ripgrep is not available in this environment");

    const QString root = gTempDir->path() + QStringLiteral("/search_limit");
    QDir().mkpath(root);
    QString content;
    for (int i = 1; i <= 30; ++i)
        content += QStringLiteral("needle line %1\n").arg(i);
    writeTextFile(root + QStringLiteral("/many.txt"), content);

    Tools::SearchTool tool;
    QJsonObject args;
    args["pattern"] = QStringLiteral("needle");
    args["path"] = root;
    args["limit"] = 5;

    const auto [output, ok] = runAsyncTool(tool, args);
    QVERIFY2(ok, qPrintable(output));
    QCOMPARE(output.count("needle line "), 5);
    QVERIFY(output.contains("5 matches limit reached. Use limit=10"));
}

void LlamaToolsTest::search_context()
{
    if (!ripgrepAvailable())
        QSKIP("ripgrep is not available in this environment");

    const QString root = gTempDir->path() + QStringLiteral("/search_ctx");
    QDir().mkpath(root);
    writeTextFile(root + QStringLiteral("/ctx.txt"), "line1\nMATCH\nline3\nline4\n");

    Tools::SearchTool tool;
    QJsonObject args;
    args["pattern"] = QStringLiteral("MATCH");
    args["path"] = root;
    args["context"] = 1;

    const auto [output, ok] = runAsyncTool(tool, args);
    QVERIFY2(ok, qPrintable(output));
    QVERIFY(output.contains(QStringLiteral("ctx.txt-1- line1")));
    QVERIFY(output.contains(QStringLiteral("ctx.txt:2: MATCH")));
    QVERIFY(output.contains(QStringLiteral("ctx.txt-3- line3")));
    // line4 lies outside the context window.
    QVERIFY(!output.contains("line4"));
}

void LlamaToolsTest::search_ignoresGitDir()
{
    if (!ripgrepAvailable())
        QSKIP("ripgrep is not available in this environment");

    const QString root = gTempDir->path() + QStringLiteral("/search_git");
    QDir().mkpath(root + QStringLiteral("/.git"));
    // ".git" holds a line with the pattern; it must never be reported.
    writeTextFile(root + QStringLiteral("/.git/config"), "[core]\n\tno_match_needle = 1\n");
    writeTextFile(root + QStringLiteral("/a.cpp"), "needle in code\n");

    Tools::SearchTool tool;
    QJsonObject args;
    args["pattern"] = QStringLiteral("needle");
    args["path"] = root;

    const auto [output, ok] = runAsyncTool(tool, args);
    QVERIFY2(ok, qPrintable(output));
    QVERIFY(output.contains(QStringLiteral("a.cpp:1: needle in code")));
    // The .git directory is never searched.
    QVERIFY(!output.contains(".git/"));
}

void LlamaToolsTest::search_findsDotfiles()
{
    if (!ripgrepAvailable())
        QSKIP("ripgrep is not available in this environment");

    const QString root = gTempDir->path() + QStringLiteral("/search_dot");
    QDir().mkpath(root + QStringLiteral("/.github/workflows"));
    writeTextFile(root + QStringLiteral("/.github/workflows/ci.yml"), "jobs: build-needle\n");
    writeTextFile(root + QStringLiteral("/a.cpp"), "other\n");

    Tools::SearchTool tool;
    QJsonObject args;
    args["pattern"] = QStringLiteral("build-needle");
    args["path"] = root;

    const auto [output, ok] = runAsyncTool(tool, args);
    QVERIFY2(ok, qPrintable(output));
    // Hidden files (e.g. GitHub workflows) are still searched.
    QVERIFY(output.contains(QStringLiteral(".github/workflows/ci.yml:1: jobs: build-needle")));
}

void LlamaToolsTest::search_badPath()
{
    if (!ripgrepAvailable())
        QSKIP("ripgrep is not available in this environment");

    Tools::SearchTool tool;
    QJsonObject args;
    args["pattern"] = QStringLiteral("x");
    args["path"] = QStringLiteral("/nonexistent/llama-search-dir");

    const auto [output, ok] = runAsyncTool(tool, args);
    QVERIFY(!ok);
    QVERIFY(output.contains("path does not exist"));
}

void LlamaToolsTest::search_summaries()
{
    Tools::SearchTool tool;
    QCOMPARE(tool.name(), QString("search"));

    QJsonObject args;
    args["pattern"] = QStringLiteral("foo bar");
    QCOMPARE(tool.oneLineSummary(args), QString("search for `foo bar`"));

    // Backticks in the pattern need a double-backtick code span.
    args["pattern"] = QStringLiteral("a`b");
    QCOMPARE(tool.oneLineSummary(args), QString("search for `` a`b ``"));

    // No pattern yet.
    QCOMPARE(tool.oneLineSummary(QJsonObject()), QString());

    // Streaming: the pattern is summarised only once its closing quote arrives.
    QCOMPARE(tool.streamingSummary(QStringLiteral("{\"pattern\": \"abc\"}")),
             QString("search for `abc`"));
    QCOMPARE(tool.streamingSummary(QStringLiteral("{\"pattern\": \"abc")), QString());
    QCOMPARE(tool.streamingSummary(QStringLiteral("{\"path\": \"x\"}")), QString());
    QCOMPARE(tool.streamingSummary(QStringLiteral("{}")), QString());

    // detailsMarkdown shows the pattern, the glob and the raw result.
    QJsonObject mdArgs;
    mdArgs["pattern"] = QStringLiteral("alpha");
    mdArgs["glob"] = QStringLiteral("*.cpp");
    const QString md = tool.detailsMarkdown(mdArgs, QStringLiteral("alpha.cpp:1: x"), true);
    QVERIFY(md.contains("Pattern: `alpha`"));
    QVERIFY(md.contains("Glob: `*.cpp`"));
    QVERIFY(md.contains("alpha.cpp:1: x"));

    // The collapsed preview shows the matches themselves, not the pattern
    // header: the default preview would cut off right after the opening
    // fence and render an empty code block.
    const QString preview
        = tool.summaryPreview(mdArgs, QStringLiteral("a.cpp:1: x\nb.cpp:2: y\nc.cpp:3: z"), true);
    QCOMPARE(preview, QStringLiteral("```\na.cpp:1: x\nb.cpp:2: y\nc.cpp:3: z\n```"));
    QVERIFY(!preview.contains("Pattern:"));

    // A long result is cut to the "Tool preview lines" count (8 by default);
    // the fence stays well-formed.
    QString longResult;
    for (int i = 1; i <= 12; ++i)
        longResult += QStringLiteral("l%1\n").arg(i);
    longResult.chop(1);
    const QString longPreview = tool.summaryPreview(mdArgs, longResult, true);
    QCOMPARE(longPreview,
             QStringLiteral("```\nl1\nl2\nl3\nl4\nl5\nl6\nl7\nl8\n```"));

    // On failure no preview: the X icon marks the call, the error text is
    // only shown in the expanded details.
    QCOMPARE(tool.summaryPreview(mdArgs, QStringLiteral("boom"), false), QString());
    QCOMPARE(tool.summaryPreview(mdArgs, QString(), true), QString());
    // A whitespace-only result would render as an empty code block.
    QCOMPARE(tool.summaryPreview(mdArgs, QStringLiteral("\n  \n"), true), QString());
}

// ============================================================================
// FindTool
// ============================================================================

void LlamaToolsTest::find_toolDefinition()
{
    Tools::FindTool tool;
    QCOMPARE(tool.name(), QString("find"));

    QJsonParseError err;
    const QJsonDocument doc = QJsonDocument::fromJson(tool.toolDefinition().toUtf8(), &err);
    QCOMPARE(err.error, QJsonParseError::NoError);
    QVERIFY(doc.isObject());

    const QJsonObject function = doc.object()["function"].toObject();
    QCOMPARE(function["name"].toString(), QString("find"));
    QVERIFY(!function["description"].toString().isEmpty());

    const QJsonObject parameters = function["parameters"].toObject();
    QCOMPARE(parameters["type"].toString(), QString("object"));
    QVERIFY(parameters["strict"].toBool());
    const QJsonObject properties = parameters["properties"].toObject();
    for (const QString &name : {QStringLiteral("pattern"), QStringLiteral("path"),
                                 QStringLiteral("limit")})
        QVERIFY2(properties.contains(name), qPrintable(name));
    const QJsonArray required = parameters["required"].toArray();
    QCOMPARE(required.size(), 1);
    QCOMPARE(required.first().toString(), QString("pattern"));
}

void LlamaToolsTest::find_run()
{
    if (!ripgrepAvailable())
        QSKIP("ripgrep is not available in this environment");

    const QString root = gTempDir->path() + QStringLiteral("/find_run");
    QDir().mkpath(root + QStringLiteral("/sub"));
    writeTextFile(root + QStringLiteral("/a.cpp"), "a\n");
    writeTextFile(root + QStringLiteral("/sub/b.cpp"), "b\n");
    writeTextFile(root + QStringLiteral("/c.h"), "c\n");

    Tools::FindTool tool;
    QJsonObject args;
    args["pattern"] = QStringLiteral("*.cpp");
    args["path"] = root;

    const auto [output, ok] = runAsyncTool(tool, args);
    QVERIFY2(ok, qPrintable(output));
    // Paths are relative to the search root; *.cpp matches nested files too.
    QVERIFY(output.contains("a.cpp"));
    QVERIFY(output.contains("sub/b.cpp"));
    QVERIFY(!output.contains("c.h"));
}

void LlamaToolsTest::find_noMatches()
{
    if (!ripgrepAvailable())
        QSKIP("ripgrep is not available in this environment");

    const QString root = gTempDir->path() + QStringLiteral("/find_none");
    QDir().mkpath(root);
    writeTextFile(root + QStringLiteral("/a.txt"), "a\n");

    Tools::FindTool tool;
    QJsonObject args;
    args["pattern"] = QStringLiteral("zzz_no_such_*");
    args["path"] = root;

    const auto [output, ok] = runAsyncTool(tool, args);
    QVERIFY(ok);
    QCOMPARE(output, QString("No files found."));
}

void LlamaToolsTest::find_limit()
{
    if (!ripgrepAvailable())
        QSKIP("ripgrep is not available in this environment");

    const QString root = gTempDir->path() + QStringLiteral("/find_limit");
    QDir().mkpath(root);
    for (int i = 1; i <= 30; ++i)
        writeTextFile(root + QStringLiteral("/file_%1.txt").arg(i), QStringLiteral("x\n"));

    Tools::FindTool tool;
    QJsonObject args;
    args["pattern"] = QStringLiteral("*.txt");
    args["path"] = root;
    args["limit"] = 5;

    const auto [output, ok] = runAsyncTool(tool, args);
    QVERIFY2(ok, qPrintable(output));
    QCOMPARE(output.count("file_"), 5);
    QVERIFY(output.contains("5 results limit reached. Use limit=10"));
}

void LlamaToolsTest::find_dotfiles()
{
    if (!ripgrepAvailable())
        QSKIP("ripgrep is not available in this environment");

    const QString root = gTempDir->path() + QStringLiteral("/find_dot");
    QDir().mkpath(root + QStringLiteral("/.github/workflows"));
    QDir().mkpath(root + QStringLiteral("/.git"));
    writeTextFile(root + QStringLiteral("/.github/workflows/ci.yml"), "jobs: b\n");
    writeTextFile(root + QStringLiteral("/.git/config"), "x\n");
    writeTextFile(root + QStringLiteral("/config"), "x\n");

    Tools::FindTool tool;
    QJsonObject args;
    args["pattern"] = QStringLiteral("*");
    args["path"] = root;

    const auto [output, ok] = runAsyncTool(tool, args);
    QVERIFY2(ok, qPrintable(output));
    // Dotfiles are listed ... but never the .git directory.
    QVERIFY(output.contains(".github/workflows/ci.yml"));
    QVERIFY(output.contains("config"));
    QVERIFY(!output.contains(".git/")); // "\.git" alone would also match ".github"
    QVERIFY(!output.contains(".git/config"));
}

void LlamaToolsTest::find_badPath()
{
    if (!ripgrepAvailable())
        QSKIP("ripgrep is not available in this environment");

    Tools::FindTool tool;
    QJsonObject args;
    args["pattern"] = QStringLiteral("*.txt");
    args["path"] = QStringLiteral("/nonexistent/llama-find-dir");

    const auto [output, ok] = runAsyncTool(tool, args);
    QVERIFY(!ok);
    QVERIFY(output.contains("does not exist"));
}

void LlamaToolsTest::find_summaries()
{
    Tools::FindTool tool;
    QCOMPARE(tool.name(), QString("find"));

    QJsonObject args;
    args["pattern"] = QStringLiteral("*.cpp");
    QCOMPARE(tool.oneLineSummary(args), QString("find files `*.cpp`"));

    QCOMPARE(tool.oneLineSummary(QJsonObject()), QString());

    QCOMPARE(tool.streamingSummary(QStringLiteral("{\"pattern\": \"*.ts\"}")),
             QString("find files `*.ts`"));
    QCOMPARE(tool.streamingSummary(QStringLiteral("{\"pattern\": \"*.ts")), QString());
    QCOMPARE(tool.streamingSummary(QStringLiteral("{}")), QString());

    QJsonObject mdArgs;
    mdArgs["pattern"] = QStringLiteral("*.json");
    mdArgs["path"] = QStringLiteral("/some/dir");
    const QString md = tool.detailsMarkdown(mdArgs, QStringLiteral("x.json"), true);
    QVERIFY(md.contains("Pattern: `*.json`"));
    QVERIFY(md.contains("Path: `/some/dir`"));
    QVERIFY(md.contains("x.json"));

    // The collapsed preview shows the file list itself, not the pattern
    // header (the default preview would render an empty code block).
    QString fileResult;
    for (int i = 1; i <= 12; ++i)
        fileResult += QStringLiteral("f%1.json\n").arg(i);
    fileResult.chop(1);
    const QString preview = tool.summaryPreview(mdArgs, fileResult, true);
    QCOMPARE(preview,
             QStringLiteral("```\nf1.json\nf2.json\nf3.json\nf4.json\nf5.json\nf6.json\nf7.json\nf8.json\n```"));
    QVERIFY(!preview.contains("Pattern:"));

    QCOMPARE(tool.summaryPreview(mdArgs, QStringLiteral("boom"), false), QString());
    QCOMPARE(tool.summaryPreview(mdArgs, QString(), true), QString());
    // A whitespace-only result would render as an empty code block.
    QCOMPARE(tool.summaryPreview(mdArgs, QStringLiteral("\n  \n"), true), QString());
}

// ============================================================================
// LsTool
// ============================================================================

void LlamaToolsTest::ls_toolDefinition()
{
    Tools::LsTool tool;
    QCOMPARE(tool.name(), QString("ls"));

    QJsonParseError err;
    const QJsonDocument doc = QJsonDocument::fromJson(tool.toolDefinition().toUtf8(), &err);
    QCOMPARE(err.error, QJsonParseError::NoError);
    QVERIFY(doc.isObject());

    const QJsonObject function = doc.object()["function"].toObject();
    QCOMPARE(function["name"].toString(), QString("ls"));
    QVERIFY(!function["description"].toString().isEmpty());

    const QJsonObject parameters = function["parameters"].toObject();
    QCOMPARE(parameters["type"].toString(), QString("object"));
    QVERIFY(parameters["strict"].toBool());
    const QJsonObject properties = parameters["properties"].toObject();
    for (const QString &name : {QStringLiteral("path"), QStringLiteral("limit")})
        QVERIFY2(properties.contains(name), qPrintable(name));
    // Nothing is required: a bare ls lists the project directory.
    QCOMPARE(parameters["required"].toArray().size(), 0);
}

void LlamaToolsTest::ls_run()
{
    const QString root = gTempDir->path() + QStringLiteral("/ls_run");
    QDir().mkpath(root + QStringLiteral("/sub"));
    writeTextFile(root + QStringLiteral("/a.cpp"), "a\n");
    writeTextFile(root + QStringLiteral("/Zebra.txt"), "z\n");
    writeTextFile(root + QStringLiteral("/.hidden"), "h\n");

    Tools::LsTool tool;
    QJsonObject args;
    args["path"] = root;

    const auto [output, ok] = runTool<Tools::LsTool>(args);
    QVERIFY2(ok, qPrintable(output));
    // Case-insensitive alphabetical order, dotfiles included, directories
    // carry a '/' suffix.
    QCOMPARE(output, QStringLiteral(".hidden\na.cpp\nsub/\nZebra.txt"));
}

void LlamaToolsTest::ls_emptyDir()
{
    const QString root = gTempDir->path() + QStringLiteral("/ls_empty");
    QDir().mkpath(root);

    Tools::LsTool tool;
    QJsonObject args;
    args["path"] = root;

    const auto [output, ok] = runTool<Tools::LsTool>(args);
    QVERIFY(ok);
    QCOMPARE(output, QString("Directory is empty."));
}

void LlamaToolsTest::ls_limit()
{
    const QString root = gTempDir->path() + QStringLiteral("/ls_limit");
    QDir().mkpath(root);
    for (int i = 1; i <= 10; ++i)
        writeTextFile(root + QStringLiteral("/file_%1.txt").arg(i), QStringLiteral("x\n"));

    Tools::LsTool tool;
    QJsonObject args;
    args["path"] = root;
    args["limit"] = 4;

    const auto [output, ok] = runTool<Tools::LsTool>(args);
    QVERIFY2(ok, qPrintable(output));
    QCOMPARE(output.count("file_"), 4);
    QVERIFY(output.contains("4 entries limit reached. Use limit=8"));
}

void LlamaToolsTest::ls_badPath()
{
    Tools::LsTool tool;
    QJsonObject args;
    args["path"] = QStringLiteral("/nonexistent/llama-ls-dir");

    const auto [output, ok] = runTool<Tools::LsTool>(args);
    QVERIFY(!ok);
    QVERIFY(output.contains("does not exist"));
}

void LlamaToolsTest::ls_summaries()
{
    Tools::LsTool tool;
    QCOMPARE(tool.name(), QString("ls"));

    QJsonObject args;
    args["path"] = QStringLiteral("src");
    QCOMPARE(tool.oneLineSummary(args), QString("list directory `src`"));
    QCOMPARE(tool.oneLineSummary(QJsonObject()), QString("list directory `.`"));

    QCOMPARE(tool.streamingSummary(QStringLiteral("{\"path\": \"src\"}")),
             QString("list directory `src`"));
    // While the path is not (fully) visible yet, fall back to the default.
    QCOMPARE(tool.streamingSummary(QStringLiteral("{\"path\": \"src")),
             QString("list directory `.`"));
    QCOMPARE(tool.streamingSummary(QStringLiteral("{}")), QString("list directory `.`"));

    QJsonObject mdArgs;
    mdArgs["path"] = QStringLiteral("/some/dir");
    const QString md = tool.detailsMarkdown(mdArgs, QStringLiteral("a.txt\nsub/"), true);
    QVERIFY(md.contains("Path: `/some/dir`"));
    QVERIFY(md.contains("a.txt"));

    // The collapsed preview shows the entry list itself, not the path
    // header (the default preview would render an empty code block).
    const QString preview = tool.summaryPreview(mdArgs, QStringLiteral("a.txt\nsub/\nb.txt"), true);
    QCOMPARE(preview, QStringLiteral("```\na.txt\nsub/\nb.txt\n```"));
    QVERIFY(!preview.contains("Path:"));

    QCOMPARE(tool.summaryPreview(mdArgs, QStringLiteral("boom"), false), QString());
    QCOMPARE(tool.summaryPreview(mdArgs, QString(), true), QString());
    // A whitespace-only result would render as an empty code block.
    QCOMPARE(tool.summaryPreview(mdArgs, QStringLiteral("\n  \n"), true), QString());
}

// ============================================================================
// GetDatetimeTool / GetInfoTool
// ============================================================================

void LlamaToolsTest::getdatetime_toolDefinition()
{
    Tools::GetDatetimeTool tool;
    QCOMPARE(tool.name(), QString("get_datetime"));

    QJsonParseError err;
    const QJsonDocument doc = QJsonDocument::fromJson(tool.toolDefinition().toUtf8(), &err);
    QCOMPARE(err.error, QJsonParseError::NoError);
    QVERIFY(doc.isObject());

    const QJsonObject function = doc.object()["function"].toObject();
    QCOMPARE(function["name"].toString(), QString("get_datetime"));
    QVERIFY(!function["description"].toString().isEmpty());

    // The tool takes no arguments.
    const QJsonObject parameters = function["parameters"].toObject();
    QCOMPARE(parameters["type"].toString(), QString("object"));
    QVERIFY(parameters["strict"].toBool());
    QCOMPARE(parameters["properties"].toObject().size(), 0);
    QCOMPARE(parameters["required"].toArray().size(), 0);

    QCOMPARE(tool.oneLineSummary(QJsonObject()), QString("get current time"));
}

void LlamaToolsTest::getdatetime_run()
{
    const auto [output, ok] = runTool<Tools::GetDatetimeTool>({});
    QVERIFY2(ok, qPrintable(output));

    // Local ISO 8601 with the explicit UTC offset, plus the IANA zone name.
    const QRegularExpression pattern(
        QStringLiteral("^\\d{4}-\\d{2}-\\d{2}T\\d{2}:\\d{2}:\\d{2}[+-]\\d{2}:\\d{2} "
                       "\\([^()]+\\)$"));
    QVERIFY2(pattern.match(output).hasMatch(), qPrintable(output));
    QVERIFY(output.endsWith(QStringLiteral("(")
                                 + QString::fromUtf8(QTimeZone::systemTimeZoneId())
                                 + QStringLiteral(")")));

    // The reported time must be the current one (within a generous margin),
    // and the offset part must match the system time zone's offset.
    const int sep = output.lastIndexOf(QLatin1Char(' '));
    const QString iso = output.left(sep);
    const QDateTime reported =
        QDateTime::fromString(iso.left(19), QStringLiteral("yyyy-MM-dd'T'HH:mm:ss"));
    QVERIFY(reported.isValid());
    QVERIFY(qAbs(QDateTime::currentDateTime().secsTo(reported)) < 60);
    const int offsetSeconds = QTimeZone::systemTimeZone().offsetFromUtc(reported);
    const QString expectedOffset = QString::asprintf("%c%02d:%02d",
                                                     offsetSeconds < 0 ? '-' : '+',
                                                     qAbs(offsetSeconds) / 3600,
                                                     (qAbs(offsetSeconds) % 3600) / 60);
    QCOMPARE(iso.right(6), expectedOffset);
}

void LlamaToolsTest::getinfo_toolDefinition()
{
    Tools::GetInfoTool tool;
    QCOMPARE(tool.name(), QString("get_info"));

    QJsonParseError err;
    const QJsonDocument doc = QJsonDocument::fromJson(tool.toolDefinition().toUtf8(), &err);
    QCOMPARE(err.error, QJsonParseError::NoError);
    QVERIFY(doc.isObject());

    const QJsonObject function = doc.object()["function"].toObject();
    QCOMPARE(function["name"].toString(), QString("get_info"));
    QVERIFY(!function["description"].toString().isEmpty());

    // The tool takes no arguments.
    const QJsonObject parameters = function["parameters"].toObject();
    QCOMPARE(parameters["type"].toString(), QString("object"));
    QVERIFY(parameters["strict"].toBool());
    QCOMPARE(parameters["properties"].toObject().size(), 0);
    QCOMPARE(parameters["required"].toArray().size(), 0);

    QCOMPARE(tool.oneLineSummary(QJsonObject()), QString("get runtime info"));
}

void LlamaToolsTest::getinfo_run()
{
    // Pin the tools' working directory (the "current directory" from the
    // settings) for the duration of the call, restore it right after.
    const QString saved = settings().workingDirectory.value();
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    settings().workingDirectory.setValue(dir.path());

    const auto [output, ok] = runTool<Tools::GetInfoTool>({});
    settings().workingDirectory.setValue(saved);

    QVERIFY2(ok, qPrintable(output));
    const QStringList lines = output.split(QLatin1Char('\n'));
    QCOMPARE(lines.size(), 2);
    QCOMPARE(lines.first(), QStringLiteral("OS: ") + QSysInfo::prettyProductName());
    // The tool reports the working directory through FilePath::toUserOutput(), which uses the
    // platform's native separator (backslash on Windows), so build the expectation with the same conversion rather than dir.path().
    QCOMPARE(lines.last(), QStringLiteral("Working directory: ")
                               + Utils::FilePath::fromString(dir.path()).toUserOutput());
}

// ============================================================================
// Ripgrep (download module)
// ============================================================================

void LlamaToolsTest::ripgrep_metadata()
{
    QCOMPARE(Tools::Ripgrep::version(), QString("16.0.0"));
    QCOMPARE(Tools::Ripgrep::dialogTitle(), QString("Download ripgrep"));
    // This build targets a supported desktop platform.
    QVERIFY(Tools::Ripgrep::isSupportedPlatform());
    // The downloaded copy lives under a per-version user resource directory.
    const Utils::FilePath dir = Tools::Ripgrep::downloadDirectory();
    const QString dirString = dir.toUserOutput();
    QVERIFY2(dirString.endsWith(Tools::Ripgrep::version()), qPrintable(dirString));
}

void LlamaToolsTest::ripgrep_resolvedPath()
{
    const Utils::FilePath resolved = Tools::Ripgrep::resolvedPath();
    if (resolved.isEmpty()) {
        // Neither a system nor a downloaded copy exists.
        QVERIFY(!Tools::Ripgrep::isDownloaded());
        // The search tool then points at the settings-page download.
        Tools::SearchTool tool;
        QJsonObject args;
        args["pattern"] = QStringLiteral("x");
        const auto [output, ok] = runAsyncTool(tool, args);
        QVERIFY(!ok);
        QVERIFY(output.contains("tools settings page"));
    } else {
        QVERIFY(resolved.isFile());
    }
}

// ============================================================================
// Factory registration
// ============================================================================

void LlamaToolsTest::factory_applyPatch()
{
    auto &factory = ToolFactory::instance();
    auto tool = factory.create("apply_patch");
    QVERIFY(tool != nullptr);
    QCOMPARE(tool->name(), QString("apply_patch"));
}

void LlamaToolsTest::factory_webTools()
{
    auto &factory = ToolFactory::instance();
    for (const QString &name : {QStringLiteral("webfetch"), QStringLiteral("websearch")}) {
        auto tool = factory.create(name);
        QVERIFY2(tool != nullptr, qPrintable(name));
        QCOMPARE(tool->name(), name);
    }
}

void LlamaToolsTest::factory_task()
{
    auto &factory = ToolFactory::instance();
    auto tool = factory.create("task");
    QVERIFY(tool != nullptr);
    QCOMPARE(tool->name(), QString("task"));
}

void LlamaToolsTest::factory_searchFind()
{
    auto &factory = ToolFactory::instance();
    for (const QString &name : {QStringLiteral("search"), QStringLiteral("find")}) {
        auto tool = factory.create(name);
        QVERIFY2(tool != nullptr, qPrintable(name));
        QCOMPARE(tool->name(), name);
    }
}

void LlamaToolsTest::factory_infoTools()
{
    auto &factory = ToolFactory::instance();
    for (const QString &name : {QStringLiteral("get_datetime"), QStringLiteral("get_info")}) {
        auto tool = factory.create(name);
        QVERIFY2(tool != nullptr, qPrintable(name));
        QCOMPARE(tool->name(), name);
    }
}

// ============================================================================
// McpServerConfig (configured MCP servers, settings JSON)
// ============================================================================

void LlamaToolsTest::mcpserverconfig_jsonRoundTrip()
{
    Tools::McpServerConfig a;
    a.name = QStringLiteral("Alpha");
    a.url = QUrl(QStringLiteral("http://127.0.0.1:1234/mcp"));
    a.headers = {QStringLiteral("Authorization: Bearer token123")};

    Tools::McpServerConfig b;
    b.name = QStringLiteral("Beta");
    b.url = QUrl(QStringLiteral("https://mcp.example.com/sse"));

    const QVector<Tools::McpServerConfig> servers = {a, b};
    const QVector<Tools::McpServerConfig> restored =
            Tools::McpServerConfig::fromJson(Tools::McpServerConfig::toJson(servers));

    QCOMPARE(restored.size(), 2);
    QCOMPARE(restored[0].name, a.name);
    QCOMPARE(restored[0].url, a.url);
    QCOMPARE(restored[0].headers, a.headers);
    QCOMPARE(restored[1].name, b.name);
    QCOMPARE(restored[1].url, b.url);
    QVERIFY(restored[1].headers.isEmpty());
}

void LlamaToolsTest::mcpserverconfig_invalidEntriesSkipped()
{
    // Empty and malformed input yields an empty list.
    QVERIFY(Tools::McpServerConfig::fromJson(QString()).isEmpty());
    QVERIFY(Tools::McpServerConfig::fromJson(QStringLiteral("{not json")).isEmpty());

    // Invalid entries (empty name, non-http(s) URL) are dropped, valid
    // ones kept; blank headers are dropped too.
    const QString json = QStringLiteral(
        "[{\"name\": \"\", \"url\": \"http://ok.example/mcp\"},"
        "{\"name\": \"Bad\", \"url\": \"ftp://nope.example/mcp\"},"
        "{\"name\": \"Fine\", \"url\": \"http://fine.example/mcp\","
        "\"headers\": [\"Authorization: Bearer x\", \"   \"]},"
        "{\"name\": \"Fine\", \"url\": \"http://duplicate.example/mcp\"}]");
    const QVector<Tools::McpServerConfig> servers = Tools::McpServerConfig::fromJson(json);
    QCOMPARE(servers.size(), 1);
    QCOMPARE(servers.first().name, QString("Fine"));
    // The first entry with a name wins over a later duplicate.
    QCOMPARE(servers.first().url, QUrl(QStringLiteral("http://fine.example/mcp")));
    QCOMPARE(servers.first().headers, QStringList{QStringLiteral("Authorization: Bearer x")});
}

void LlamaToolsTest::mcpserverconfig_stdioRoundTrip()
{
    Tools::McpServerConfig a;
    a.name = QStringLiteral("fs");
    a.command = QStringLiteral("npx");
    // An empty argument is positional and must survive the round-trip.
    a.args = {QStringLiteral("-y"), QString(), QStringLiteral("@modelcontextprotocol/server-filesystem"),
              QStringLiteral("/tmp")};
    a.env = {{QStringLiteral("FOO"), QStringLiteral("bar")}};
    a.cwd = QStringLiteral("/tmp");
    a.timeoutMs = 30000;
    a.sandbox = true;

    Tools::McpServerConfig b;
    b.name = QStringLiteral("plain");
    b.command = QStringLiteral("my-server");

    const QVector<Tools::McpServerConfig> servers = {a, b};
    const QVector<Tools::McpServerConfig> restored =
            Tools::McpServerConfig::fromJson(Tools::McpServerConfig::toJson(servers));

    QCOMPARE(restored.size(), 2);
    QVERIFY(restored[0].isStdio());
    QCOMPARE(restored[0].name, a.name);
    QCOMPARE(restored[0].command, a.command);
    QCOMPARE(restored[0].args, a.args);
    QCOMPARE(restored[0].env, a.env);
    QCOMPARE(restored[0].cwd, a.cwd);
    QCOMPARE(restored[0].timeoutMs, 30000);
    QVERIFY(restored[0].sandbox.has_value());
    QVERIFY(*restored[0].sandbox);
    QVERIFY(restored[0].isValid());

    // The defaults are not stored: a plain stdio server round-trips without
    // a timeout or a sandbox override.
    QVERIFY(restored[1].isStdio());
    QCOMPARE(restored[1].timeoutMs, 600000);
    QVERIFY(!restored[1].sandbox.has_value());
}

void LlamaToolsTest::mcpserverconfig_cursorFormatImport()
{
    // The Cursor-style "mcpServers" object imports: stdio entries
    // (command/args/env/cwd/timeout_ms) and remote ones (url).
    const QString json = QStringLiteral(
        "{\"mcpServers\": {"
        "\"fs\": {\"command\": \"npx\", \"args\": [\"-y\", \"server-fs\"], "
        "\"env\": {\"HOME\": \"/tmp\"}, \"cwd\": \"/work\", \"timeout_ms\": 15000},"
        "\"remote\": {\"url\": \"https://example.com/mcp\", "
        "\"headers\": {\"Authorization\": \"Bearer x\"}},"
        "\"broken\": {\"args\": [\"x\"]}}}");
    const QVector<Tools::McpServerConfig> servers = Tools::McpServerConfig::fromJson(json);
    QCOMPARE(servers.size(), 2);

    QCOMPARE(servers[0].name, QString("fs"));
    QVERIFY(servers[0].isStdio());
    QCOMPARE(servers[0].args, (QStringList{QStringLiteral("-y"), QStringLiteral("server-fs")}));
    QCOMPARE(servers[0].env.value(QStringLiteral("HOME")), QString("/tmp"));
    QCOMPARE(servers[0].cwd, QString("/work"));
    QCOMPARE(servers[0].timeoutMs, 15000);

    QCOMPARE(servers[1].name, QString("remote"));
    QVERIFY(!servers[1].isStdio());
    QCOMPARE(servers[1].url, QUrl(QStringLiteral("https://example.com/mcp")));
    // Cursor's object-form headers import as raw "Name: value" strings.
    QCOMPARE(servers[1].headers, QStringList{QStringLiteral("Authorization: Bearer x")});
}

// McpClient over stdio against the fake server fixture: handshake,
// pagination, result shapes, cancellation and the list_changed refresh.
void LlamaToolsTest::mcpstdio_client()
{
    const QString script = QFINDTESTDATA("fixtures/fake_mcp_server.py");
    QVERIFY2(QFileInfo(script).exists(), qPrintable(script));

    QString python = QStandardPaths::findExecutable("python3");
    if (python.isEmpty())
        python = QStringLiteral("/usr/bin/python3");
    if (!QFileInfo(python).isExecutable())
        QSKIP("python3 not found; the stdio MCP client test needs it");

    Tools::McpServerConfig config;
    config.name = QStringLiteral("fake");
    config.command = python;
    config.args = {script};
    config.sandbox = false; // no sandbox in the test environment
    config.timeoutMs = 10000;

    Tools::McpClient client;
    client.connectTo(config);
    QTRY_VERIFY_WITH_TIMEOUT(client.isConnected(), 15000);

    // The handshake discovered both tools, across two tools/list pages.
    QTRY_VERIFY_WITH_TIMEOUT(client.tools().size() == 2, 5000);
    QVERIFY(client.isToolKnown("echo"));
    QVERIFY(client.isToolKnown("screenshot"));

    auto callAndWait = [&client](const QString &name, const QJsonObject &args,
                                 QString &output, bool &ok) {
        bool done = false;
        ok = false;
        output.clear();
        client.callTool(name, args, [&done, &output, &ok](const QString &out, bool success) {
            output = out;
            ok = success;
            done = true;
        });
        QTRY_VERIFY_WITH_TIMEOUT(done, 5000);
    };

    // A text result.
    QString output;
    bool ok = false;
    callAndWait(QStringLiteral("echo"), QJsonObject{{"msg", "hello"}}, output, ok);
    QVERIFY(ok);
    QCOMPARE(output, QString("echo: hello"));

    // An image result rides along as a tool-result image attachment.
    callAndWait(QStringLiteral("screenshot"), QJsonObject(), output, ok);
    QVERIFY(ok);
    QString text;
    QString dataUrl;
    QVERIFY(splitToolResultImage(output, text, dataUrl));
    QVERIFY(dataUrl.startsWith(QLatin1String("data:image/png;base64,")));

    // An isError result is reported as a failure.
    callAndWait(QStringLiteral("boom"), QJsonObject(), output, ok);
    QVERIFY(!ok);
    QCOMPARE(output, QString("kaboom"));

    // Cancelling a call tells the server to abandon the work (verified via
    // the server's last_cancelled tool) and fails the call.
    bool done = false;
    ok = false;
    output.clear();
    const quint32 callId =
            client.callTool(QStringLiteral("slow"), QJsonObject(),
                            [&done, &output, &ok](const QString &out, bool success) {
                                output = out;
                                ok = success;
                                done = true;
                            });
    QVERIFY(callId != 0);
    QTest::qWait(200);
    client.cancelToolCall(callId, QStringLiteral("user stopped"));
    QVERIFY(done);
    QVERIFY(!ok);
    QVERIFY(output.contains(QStringLiteral("user stopped")));

    callAndWait(QStringLiteral("last_cancelled"), QJsonObject(), output, ok);
    QVERIFY(ok);
    QVERIFY(output.contains(QStringLiteral("user stopped")));

    // A tools/list_changed notification refreshes the tool list (the fake
    // server grows an "extra" tool after a reload).
    callAndWait(QStringLiteral("reload"), QJsonObject(), output, ok);
    QVERIFY(ok);
    QTRY_VERIFY_WITH_TIMEOUT(client.isToolKnown("extra"), 5000);

    // Disconnecting cleans everything up.
    client.disconnectFromServer();
    QVERIFY(!client.isConnected());
    QVERIFY(client.tools().isEmpty());
}

// A sandboxed stdio server is launched through the shared platform wrapper;
// the wrapper's arguments must carry the profile *and* the server command.
void LlamaToolsTest::mcpstdio_sandboxedClient()
{
#if defined(Q_OS_MACOS)
    if (QStandardPaths::findExecutable(QStringLiteral("sandbox-exec")).isEmpty())
        QSKIP("sandbox-exec not found; the sandboxed stdio MCP test needs it");

    // Nested sandboxing (running the tests inside an already-sandboxed
    // process) is not permitted by Seatbelt; skip when sandbox_apply fails.
    {
        QProcess probe;
        probe.start(QStringLiteral("sandbox-exec"),
                    {QStringLiteral("-p"), QStringLiteral("(version 1)(allow default)"),
                     QStringLiteral("/usr/bin/true")});
        probe.waitForFinished(5000);
        if (probe.exitStatus() != QProcess::NormalExit || probe.exitCode() != 0)
            QSKIP("nested sandbox-exec is not permitted in this environment");
    }

    const QString script = QFINDTESTDATA("fixtures/fake_mcp_server.py");
    QVERIFY2(QFileInfo(script).exists(), qPrintable(script));

    QString python = QStandardPaths::findExecutable("python3");
    if (python.isEmpty())
        python = QStringLiteral("/usr/bin/python3");
    if (!QFileInfo(python).isExecutable())
        QSKIP("python3 not found; the stdio MCP client test needs it");

    // Pin the global sandbox settings the Seatbelt profile is built from.
    const SandboxTestEnv env;

    QTemporaryDir dir;
    QVERIFY(dir.isValid());

    Tools::McpServerConfig config;
    config.name = QStringLiteral("fake-sandboxed");
    config.command = python;
    config.args = {script};
    config.cwd = dir.path(); // the sandbox grants this read-write
    config.sandbox = true;   // per-server override: always sandboxed
    config.timeoutMs = 10000;

    Tools::McpClient client;
    client.connectTo(config);
    QTRY_VERIFY_WITH_TIMEOUT(client.isConnected(), 15000);

    // The handshake worked through the sandbox wrapper.
    QVERIFY(client.isToolKnown("echo"));

    bool done = false;
    bool ok = false;
    QString output;
    client.callTool(QStringLiteral("echo"), QJsonObject{{"msg", "sandboxed"}},
                    [&done, &output, &ok](const QString &out, bool success) {
                        output = out;
                        ok = success;
                        done = true;
                    });
    QTRY_VERIFY_WITH_TIMEOUT(done, 5000);
    QVERIFY(ok);
    QCOMPARE(output, QString("echo: sandboxed"));

    client.disconnectFromServer();
#else
    QSKIP("the sandboxed stdio MCP test covers the macOS Seatbelt backend");
#endif
}

// A permanent failure (a command that cannot start) schedules no reconnect,
// but an identical connectTo() re-handshakes, so a fixed environment recovers.
void LlamaToolsTest::mcpstdio_permanentFailureRetry()
{
    Tools::McpServerConfig config;
    config.name = QStringLiteral("broken");
    config.command = QStringLiteral("/nonexistent/mcp-server-binary");
    config.sandbox = false;

    Tools::McpClient client;
    int connectedChanges = 0;
    QObject::connect(&client, &Tools::McpClient::connectedChanged,
                     [&connectedChanges] { ++connectedChanges; });
    client.connectTo(config);
    QTRY_VERIFY_WITH_TIMEOUT(client.diagnostics().contains(QStringLiteral("failed to start")),
                             5000);

    // The permanent failure does not schedule a reconnect: nothing happens on its own.
    QTest::qWait(500);
    const int changesAfterFailure = connectedChanges;

    // An identical connectTo() re-handshakes (the recovery path).
    client.connectTo(config);
    QTRY_VERIFY_WITH_TIMEOUT(connectedChanges > changesAfterFailure, 5000);
    QTRY_VERIFY_WITH_TIMEOUT(client.diagnostics().contains(QStringLiteral("failed to start")),
                             5000);
    client.disconnectFromServer();
}

// The Seatbelt profile is shared by the bash tool and the sandboxed stdio
// MCP servers; check its load-bearing pieces.
void LlamaToolsTest::macossandbox_profile()
{
#if defined(Q_OS_MACOS)
    // The profile is built from the global sandbox settings; pin the ones the
    // assertions depend on so the test does not follow the user's settings.
    const SandboxTestEnv env;
    const bool oldNetwork = settings().sandboxAllowNetwork();
    struct Guard
    {
        bool net;
        ~Guard() { settings().sandboxAllowNetwork.setValue(net); }
    } guard{ oldNetwork };
    settings().sandboxAllowNetwork.setValue(false);
    const QString profile =
            Tools::macSandboxProfile(QStringLiteral("/tmp/llama-mcp-test-project"));
    QVERIFY(profile.contains(QStringLiteral("(version 1)")));
    QVERIFY(profile.contains(QStringLiteral("(allow default)")));
    QVERIFY(profile.contains(QStringLiteral("(deny file-write*)")));
    // The working directory is writable (its canonical spelling, /tmp being
    // a symlink to /private/tmp, still contains the literal path).
    QVERIFY(profile.contains(QStringLiteral("/tmp/llama-mcp-test-project")));
    // .qtcreator stays write-protected inside the writable locations.
    QVERIFY(profile.contains(QStringLiteral("[Qq][Tt][Cc][Rr][Ee][Aa][Tt][Oo][Rr]")));
    // The network is blocked (pinned to blocked above, whatever the settings
    // say).
    QVERIFY(profile.contains(QStringLiteral("(deny network*)")));
#endif
}

// McpTool / remote tool provider (MCP servers)
// ============================================================================

void LlamaToolsTest::mcptool_toolDefinition()
{
    Tools::McpTool tool(QStringLiteral("some_mcp_tool"));
    QCOMPARE(tool.name(), QString("some_mcp_tool"));

    // No MCP server is connected in the test environment, so the definition
    // must fall back to a generic (but valid) schema.
    const QString def = tool.toolDefinition();
    QJsonParseError err;
    const QJsonDocument doc = QJsonDocument::fromJson(def.toUtf8(), &err);
    QCOMPARE(err.error, QJsonParseError::NoError);

    const QJsonObject function = doc.object()["function"].toObject();
    QCOMPARE(function["name"].toString(), QString("some_mcp_tool"));
    QVERIFY(!function["description"].toString().isEmpty());
    QCOMPARE(function["parameters"].toObject()["type"].toString(), QString("object"));
}

void LlamaToolsTest::mcptool_oneLineSummary()
{
    Tools::McpTool tool(QStringLiteral("build_project"));

    QJsonObject args;
    args["project_path"] = "CMakeLists.txt";
    QCOMPARE(tool.oneLineSummary(args), QString("build_project CMakeLists.txt"));

    // No arguments - just the tool name
    QCOMPARE(tool.oneLineSummary(QJsonObject()), QString("build_project"));

    // Non-string arguments are stringified compactly
    QJsonObject num;
    num["timeout"] = 30;
    QCOMPARE(Tools::McpTool(QStringLiteral("x")).oneLineSummary(num), QString("x {\"timeout\":30}"));

    // Long values are truncated with an ellipsis
    QJsonObject longArg;
    longArg["path"] = QString(100, QLatin1Char('a'));
    QVERIFY(Tools::McpTool(QStringLiteral("t")).oneLineSummary(longArg).endsWith(QLatin1String("...")));
}

void LlamaToolsTest::mcptool_streamingSummary()
{
    Tools::McpTool tool(QStringLiteral("project_open"));

    QCOMPARE(tool.streamingSummary(QStringLiteral("{\"path\": \"~/Projects/foo")), QString("project_open ~/Projects/foo"));

    QCOMPARE(tool.streamingSummary(QStringLiteral("{\"path\": \"")), QString());
    QCOMPARE(tool.streamingSummary(QStringLiteral("{\"path\": 42}")), QString());

    QCOMPARE(tool.streamingSummary(QStringLiteral("{}")), QString());
    QCOMPARE(tool.streamingSummary(QString()), QString());
}

void LlamaToolsTest::mcptool_detailsMarkdown()
{
    Tools::McpTool tool(QStringLiteral("build_project"));

    QJsonObject args;
    args["project_path"] = "CMakeLists.txt";
    const QString md = tool.detailsMarkdown(args, QStringLiteral("Build succeeded"), true);
    QVERIFY(md.contains("**Arguments**"));
    QVERIFY(md.contains("CMakeLists.txt"));
    QVERIFY(md.contains("Build succeeded"));
    QVERIFY(md.contains("```"));

    // Nothing to show
    QCOMPARE(tool.detailsMarkdown(QJsonObject(), QString(), true), QString());

    // A failed call has no error header; the result still carries the error
    QVERIFY(tool.detailsMarkdown(args, QStringLiteral("MCP tool failed: boom"), false)
                .contains(QStringLiteral("MCP tool failed: boom")));
    QVERIFY(!md.startsWith(QStringLiteral("**Error**")));
}

void LlamaToolsTest::factory_remoteProvider()
{
    auto &factory = ToolFactory::instance();
    FakeRemoteProvider provider;
    factory.setRemoteToolProvider(&provider);

    // Local tools are unaffected.
    QVERIFY(factory.create("apply_patch") != nullptr);

    // Remote tools are available through the same factory.
    auto remote = factory.create("remote_tool_a");
    QVERIFY(remote != nullptr);
    QCOMPARE(remote->name(), QString("remote_tool_a"));

    // creatorsList exposes both local and remote names.
    const QStringList list = factory.creatorsList();
    QVERIFY(list.contains("apply_patch"));
    QVERIFY(list.contains("remote_tool_a"));
    QVERIFY(list.contains("remote_tool_b"));

    // Without a provider the remote tools disappear again.
    factory.setRemoteToolProvider(nullptr);
    QVERIFY(factory.create("remote_tool_a") == nullptr);
    QVERIFY(!factory.creatorsList().contains("remote_tool_a"));
}

// WebUtils (task-tree based HTTP)

void LlamaToolsTest::webutils_httpGet()
{
    quint16 port = 0;
    {
        MiniHttpServer server(QByteArrayLiteral("hello world"),
                              QByteArrayLiteral("text/plain; charset=utf-8"));
        QVERIFY(server.start(port));

        const WebResult result = runHttpCall([&](Tools::HttpResponseCallback callback) {
            Tools::httpGet(QStringLiteral("http://127.0.0.1:%1/greet").arg(port),
                           10,
                           1024 * 1024,
                           std::move(callback));
        });
        QVERIFY2(result.finished, "httpGet callback was not invoked");
        QCOMPARE(result.error, QString());
        QCOMPARE(result.body, QByteArrayLiteral("hello world"));
        QCOMPARE(result.contentType, QString("text/plain; charset=utf-8"));
        QCOMPARE(result.statusCode, 200);
    }
}

void LlamaToolsTest::webutils_httpStatusCode()
{
    // A 429 answer is a transfer error for QNetworkReply, but the status code
    // must still reach the callback (the websearch tool retries on it).
    quint16 port = 0;
    {
        MiniHttpServer server(QByteArrayLiteral("{}"),
                              QByteArrayLiteral("application/json"),
                              429);
        QVERIFY(server.start(port));

        const WebResult result = runHttpCall([&](Tools::HttpResponseCallback callback) {
            Tools::httpGet(QStringLiteral("http://127.0.0.1:%1/limited").arg(port),
                           10,
                           1024 * 1024,
                           std::move(callback));
        });
        QVERIFY2(result.finished, "httpGet callback was not invoked");
        QVERIFY(!result.error.isEmpty());
        QCOMPARE(result.statusCode, 429);
        // The response body still reaches the callback alongside the error.
        QCOMPARE(result.body, QByteArrayLiteral("{}"));
    }
}

void LlamaToolsTest::webutils_httpPost()
{
    quint16 port = 0;
    {
        MiniHttpServer server({}, {}); // Echoes the POST body.
        QVERIFY(server.start(port));

        QList<QPair<QByteArray, QByteArray>> headers;
        headers.append({QByteArrayLiteral("X-Test"), QByteArrayLiteral("1")});

        const WebResult result = runHttpCall([&](Tools::HttpResponseCallback callback) {
            Tools::httpPost(QStringLiteral("http://127.0.0.1:%1/echo").arg(port),
                            QByteArrayLiteral("the-payload"),
                            headers,
                            10,
                            1024 * 1024,
                            std::move(callback));
        });
        QVERIFY2(result.finished, "httpPost callback was not invoked");
        QCOMPARE(result.error, QString());
        QCOMPARE(result.body, QByteArrayLiteral("the-payload"));
        QCOMPARE(result.contentType, QString("text/plain"));
    }
}

void LlamaToolsTest::webutils_httpGetTooLarge()
{
    quint16 port = 0;
    {
        const QByteArray largeBody(256 * 1024, 'x');
        MiniHttpServer server(largeBody, QByteArrayLiteral("application/octet-stream"));
        QVERIFY(server.start(port));

        const WebResult result = runHttpCall([&](Tools::HttpResponseCallback callback) {
            Tools::httpGet(QStringLiteral("http://127.0.0.1:%1/large").arg(port),
                           10,
                           64 * 1024,
                           std::move(callback));
        });
        QVERIFY2(result.finished, "httpGet callback was not invoked");
        QVERIFY(result.error.contains(QLatin1String("size limit")));
        QVERIFY(result.body.isEmpty());
    }
}

void LlamaToolsTest::messageToMarkdown_userAssistant()
{
    Message user;
    user.role = "user";
    user.content = "What is 2+2?";

    Message assistant;
    assistant.role = "assistant";
    assistant.content = "It is 4.";

    QCOMPARE(ChatManager::messageToMarkdown(user),
             QStringLiteral("### User\n\nWhat is 2+2?\n\n"));
    QCOMPARE(ChatManager::messageToMarkdown(assistant),
             QStringLiteral("### Assistant\n\nIt is 4.\n\n"));
}

void LlamaToolsTest::messageToMarkdown_thinkingSection()
{
    Message assistant;
    assistant.role = "assistant";
    assistant.reasoning = QStringLiteral("let me think");
    assistant.content = QStringLiteral("4");

    const QString md = ChatManager::messageToMarkdown(assistant);
    QVERIFY2(md.contains(QStringLiteral("<details><summary>Thought</summary>\n")),
             qPrintable(md));
    QVERIFY(md.contains(QStringLiteral("let me think")));
    QVERIFY(md.contains(QStringLiteral("</details>")));
    QVERIFY(md.contains(QStringLiteral("4")));
}

void LlamaToolsTest::messageToMarkdown_toolCall()
{
    Message toolMsg;
    toolMsg.role = "tool";

    QJsonObject fn;
    fn[QStringLiteral("name")] = QStringLiteral("bash");
    fn[QStringLiteral("arguments")]
        = QStringLiteral("{\"command\":\"ls -la\"}");
    QJsonObject call;
    call[QStringLiteral("function")] = fn;
    QJsonArray calls;
    calls.append(call);

    QVariantMap callExtra;
    callExtra[QStringLiteral("tool_calls")] = calls;
    toolMsg.extra.append(callExtra);

    QJsonObject result;
    result[QStringLiteral("content")] = QStringLiteral("total 0\n");
    QVariantMap resultExtra;
    resultExtra[QStringLiteral("tool_result")] = result;
    resultExtra[QStringLiteral("tool_status")] = QStringLiteral("success");
    toolMsg.extra.append(resultExtra);

    const QString md = ChatManager::messageToMarkdown(toolMsg);
    QVERIFY2(md.startsWith(QStringLiteral("<details>\n<summary>")), qPrintable(md));
    // one-line summary of the bash tool, plus the status
    QVERIFY(md.contains(QStringLiteral("`ls -la`")));
    QVERIFY(md.contains(QStringLiteral("(success)")));
    QVERIFY(md.contains(QStringLiteral("**Arguments**")));
    QVERIFY(md.contains(QStringLiteral("\"command\"")));
    QVERIFY(md.contains(QStringLiteral("**Result**")));
    QVERIFY(md.contains(QStringLiteral("total 0")));
    QVERIFY(md.endsWith(QStringLiteral("\n</details>\n\n")));
}

// The export shows the call the message's result refers to, not the last
// entry of the tool-call list.
void LlamaToolsTest::messageToMarkdown_parallelToolCallMatch()
{
    auto callExtra = [](const QString &id, const QString &path) {
        QJsonObject fn;
        fn[QStringLiteral("name")] = QStringLiteral("edit_file");
        fn[QStringLiteral("arguments")]
            = QStringLiteral("{\"path\":\"%1\"}").arg(path);
        QJsonObject call;
        call[QStringLiteral("id")] = id;
        call[QStringLiteral("function")] = fn;
        QVariantMap extra;
        QJsonArray calls;
        calls.append(call);
        extra[QStringLiteral("tool_calls")] = calls;
        return extra;
    };

    Message toolMsg;
    toolMsg.role = "tool";
    toolMsg.extra << callExtra("call_a", "a.cpp")
                  << callExtra("call_b", "b.cpp");
    QJsonObject result;
    result[QStringLiteral("tool_call_id")] = QStringLiteral("call_a");
    result[QStringLiteral("content")] = QStringLiteral("Edited a.cpp");
    QVariantMap resultExtra;
    resultExtra[QStringLiteral("tool_result")] = result;
    resultExtra[QStringLiteral("tool_status")] = QStringLiteral("success");
    toolMsg.extra << resultExtra;

    const QString md = ChatManager::messageToMarkdown(toolMsg);
    // The FIRST call (the one the result refers to) - not the last entry.
    QVERIFY2(md.contains(QStringLiteral("a.cpp")), qPrintable(md));
    QVERIFY2(!md.contains(QStringLiteral("b.cpp")), qPrintable(md));
}

void LlamaToolsTest::messageToMarkdown_toolOnlyAssistant()
{
    // An assistant message that only carries the tool call has no content of
    // its own - it renders through the tool bubble and exports as nothing.
    Message assistant;
    assistant.role = "assistant";
    assistant.content = QString();

    QJsonObject fn;
    fn[QStringLiteral("name")] = QStringLiteral("bash");
    fn[QStringLiteral("arguments")] = QStringLiteral("{\"command\":\"ls\"}");
    QJsonObject call;
    call[QStringLiteral("function")] = fn;
    QJsonArray calls;
    calls.append(call);

    QVariantMap callExtra;
    callExtra[QStringLiteral("tool_calls")] = calls;
    assistant.extra.append(callExtra);

    QVERIFY(ChatManager::messageToMarkdown(assistant).isEmpty());

    // ...while an empty assistant message without tool calls keeps its header
    // (previous export behaviour).
    Message emptyAssistant;
    emptyAssistant.role = "assistant";
    QVERIFY(ChatManager::messageToMarkdown(emptyAssistant)
                .startsWith(QStringLiteral("### Assistant")));
}

void LlamaToolsTest::messageToMarkdown_embedsCachedMermaidSvg()
{
    // A ```mermaid block with a persisted render (a "diagram" extra entry keyed by the source) is
    // exported as a <details> section carrying the rendered SVG and the source; blocks without a cached SVG are kept verbatim.
    const QString source = QStringLiteral("flowchart LR\n  A[Start] --> B[End]");
    Message assistant;
    assistant.role = "assistant";
    assistant.content
        = QStringLiteral("Here you go:\n\n```mermaid\n%1\n```\n\nAnd an uncached one:\n\n")
              .arg(source)
          + QStringLiteral("```mermaid\ngraph TD\n  X --> Y\n```");

    QVariantMap entry;
    entry[QStringLiteral("type")] = QStringLiteral("diagram");
    entry[QStringLiteral("key")]
        = MarkdownRenderer::mermaidDiagramKey(source);
    entry[QStringLiteral("svg")]
        = QString::fromLatin1(
            QByteArray("<svg xmlns=\"http://www.w3.org/2000/svg\">cached</svg>").toBase64());
    assistant.extra.append(entry);

    const QString md = ChatManager::messageToMarkdown(assistant);
    // The cached block is replaced by the picture + source section...
    QVERIFY2(md.contains(QStringLiteral("<details>\n<summary>Mermaid diagram</summary>")),
             qPrintable(md));
    QVERIFY2(md.contains(QStringLiteral("<svg xmlns=\"http://www.w3.org/2000/svg\">cached</svg>")),
             qPrintable(md));
    // ...with the source kept in a fence below the picture...
    QVERIFY2(md.contains(QStringLiteral("```mermaid\n") + source + QStringLiteral("\n```")),
             qPrintable(md));
    // ...and the uncached block is untouched.
    QVERIFY2(md.contains(QStringLiteral("```mermaid\ngraph TD\n  X --> Y\n```")),
             qPrintable(md));
}

void LlamaToolsTest::messageToMarkdown_embedsCachedMathSvg()
{
    // $...$ and $$...$$ spans with persisted renders are exported as inline
    // SVGs; unspanned dollar signs (prices) and uncached spans stay text.
    Message assistant;
    assistant.role = "assistant";
    assistant.content
        = QStringLiteral("Inline $e^2$ and display\n\n$$\n\\frac{a}{b}\n$$\n\n")
          + QStringLiteral("Costs $5 and $10, and uncached $x^2$.");

    auto addEntry = [&assistant](const QString &key, const QString &svg) {
        QVariantMap entry;
        entry[QStringLiteral("type")] = QStringLiteral("diagram");
        entry[QStringLiteral("key")] = key;
        entry[QStringLiteral("svg")]
            = QString::fromLatin1(svg.toUtf8().toBase64());
        assistant.extra.append(entry);
    };
    addEntry(MarkdownRenderer::katexDiagramKey(QStringLiteral("e^2"), false),
             QStringLiteral("<svg>inline</svg>"));
    addEntry(MarkdownRenderer::katexDiagramKey(QStringLiteral("\\frac{a}{b}"), true),
             QStringLiteral("<svg>display</svg>"));

    const QString md = ChatManager::messageToMarkdown(assistant);
    QVERIFY2(md.contains(QStringLiteral("Inline <svg>inline</svg> and display")),
             qPrintable(md));
    QVERIFY2(md.contains(QStringLiteral("<svg>display</svg>")), qPrintable(md));
    // The prices are not a math span, and the uncached formula is kept.
    QVERIFY2(md.contains(QStringLiteral("Costs $5 and $10, and uncached $x^2$.")),
             qPrintable(md));
}

void LlamaToolsTest::messageToMarkdown_leavesUncachedDiagramsAlone()
{
    // No "diagram" entries in the extra: the export is byte-identical to the
    // plain rendering (diagrams are left as source).
    Message assistant;
    assistant.role = "assistant";
    assistant.content = QStringLiteral("```mermaid\nA --> B\n```\n\nand $x$.");

    const QString md = ChatManager::messageToMarkdown(assistant);
    QCOMPARE(md, QStringLiteral("### Assistant\n\n```mermaid\nA --> B\n```\n\nand $x$.\n\n"));
}

void LlamaToolsTest::sanitizeConversationName_singleLine()
{
    // Newlines, tabs and control characters are flattened to single spaces
    // (a multi-line model-generated title used to make the document list
    // entries span multiple lines).
    QCOMPARE(sanitizeConversationName(QStringLiteral("Line one\nLine two")),
             QStringLiteral("Line one Line two"));
    QCOMPARE(sanitizeConversationName(QStringLiteral("  a \t b\n\n c  ")),
             QStringLiteral("a b c"));
    QCOMPARE(sanitizeConversationName(QStringLiteral("\f\x01x\r\ny")),
             QStringLiteral("x y"));
    // Emojis are kept (the title prompt asks for one); they must not be
    // mangled.
    QCOMPARE(sanitizeConversationName(QStringLiteral("🚀 Fix\nthe bug")),
             QStringLiteral("🚀 Fix the bug"));
    // Whitespace-only input yields an empty name (renameConversation()
    // skips empty names).
    QVERIFY(sanitizeConversationName(QStringLiteral("\n\t ")).isEmpty());
    // Short, clean names pass through unchanged.
    QCOMPARE(sanitizeConversationName(QStringLiteral("My Chat")),
             QStringLiteral("My Chat"));
}

void LlamaToolsTest::sanitizeConversationName_lengthCap()
{
    // Long names are cut at a word boundary and get an ellipsis.
    const QString longName = QStringLiteral("word ").repeated(30).trimmed();
    const QString truncated = sanitizeConversationName(longName);
    QVERIFY(truncated.endsWith(QLatin1String("...")));
    QVERIFY(truncated.size() <= 83);
    QVERIFY(!truncated.contains(QStringLiteral(" ...")));
    // A single long word (no space near the cut point) is cut hard.
    const QString oneWord = QStringLiteral("a").repeated(100);
    const QString hardCut = sanitizeConversationName(oneWord);
    QVERIFY(hardCut.endsWith(QLatin1String("...")));
    QCOMPARE(hardCut.size(), 83);
}

void LlamaToolsTest::thinkingLevels_menuModes()
{
    // Template levels: offered as-is, unknown ones (e.g. "none") filtered
    // out.
    QCOMPARE(ChatManager::thinkingMenuLevels(
                 {QStringLiteral("none"), QStringLiteral("low"),
                  QStringLiteral("xhigh")},
                 true),
             (QStringList{QStringLiteral("default"), QStringLiteral("off"),
                          QStringLiteral("low"), QStringLiteral("xhigh")}));
    // No template levels, thinking supported: the token-budget levels.
    QCOMPARE(ChatManager::thinkingMenuLevels({}, true),
             (QStringList{QStringLiteral("default"), QStringLiteral("off"),
                          QStringLiteral("low"), QStringLiteral("medium"),
                          QStringLiteral("high"), QStringLiteral("max")}));
    // No template levels, no thinking: only the base entries.
    QCOMPARE(ChatManager::thinkingMenuLevels({}, false),
             (QStringList{QStringLiteral("default"), QStringLiteral("off")}));
    // A stored level the menu offers is kept...
    QCOMPARE(ChatManager::resolveThinkingLevel(
                 ChatManager::thinkingMenuLevels({}, true),
                 QStringLiteral("high")),
             QStringLiteral("high"));
    // ...a level the menu lacks (the model changed) resolves to "default".
    QCOMPARE(ChatManager::resolveThinkingLevel(
                 ChatManager::thinkingMenuLevels({QStringLiteral("low")}, true),
                 QStringLiteral("max")),
             QStringLiteral("default"));
}

void LlamaToolsTest::thinkingPayload_budgetMode()
{
    // A Qwen-style template honours no reasoning_effort level, so the
    // levels are token budgets.
    LlamaCppServerProps props;
    props.chat_template = QStringLiteral(
        "{{ bos_token }}{% if enable_thinking %}think");

    QJsonObject payload;
    ChatManager::addThinkingPayloadParams(payload, props, QStringLiteral("low"));
    QCOMPARE(payload.value("chat_template_kwargs").toObject()
                 .value(QStringLiteral("enable_thinking"))
                 .toBool(),
             true);
    QCOMPARE(payload.value("thinking_budget_tokens").toInt(), 512);
    QVERIFY(!payload.contains(QStringLiteral("reasoning_effort")));

    ChatManager::addThinkingPayloadParams(payload = {}, props,
                                          QStringLiteral("medium"));
    QCOMPARE(payload.value("thinking_budget_tokens").toInt(), 2048);

    ChatManager::addThinkingPayloadParams(payload = {}, props,
                                          QStringLiteral("high"));
    QCOMPARE(payload.value("thinking_budget_tokens").toInt(), 8192);

    // "max" is unlimited: the kwarg is injected, no budget.
    ChatManager::addThinkingPayloadParams(payload = {}, props,
                                          QStringLiteral("max"));
    QCOMPARE(payload.value("chat_template_kwargs").toObject()
                 .value(QStringLiteral("enable_thinking"))
                 .toBool(),
             true);
    QVERIFY(!payload.contains(QStringLiteral("thinking_budget_tokens")));

    // "off" disables thinking in the template's kwarg.
    ChatManager::addThinkingPayloadParams(payload = {}, props,
                                          QStringLiteral("off"));
    QCOMPARE(payload.value("chat_template_kwargs").toObject()
                 .value(QStringLiteral("enable_thinking"))
                 .toBool(),
             false);
    QVERIFY(!payload.contains(QStringLiteral("thinking_budget_tokens")));

    // A template with no known kwarg falls back to "enable_thinking" like
    // the web UI does.
    LlamaCppServerProps plain;
    plain.chat_template = QStringLiteral("<think>\n{{ content }}\n</think>");
    ChatManager::addThinkingPayloadParams(payload = {}, plain,
                                          QStringLiteral("low"));
    QCOMPARE(payload.value("chat_template_kwargs").toObject()
                 .value(QStringLiteral("enable_thinking"))
                 .toBool(),
             true);
    QCOMPARE(payload.value("thinking_budget_tokens").toInt(), 512);

    // "default" sends nothing.
    ChatManager::addThinkingPayloadParams(payload = {}, props,
                                          QStringLiteral("default"));
    QVERIFY(payload.isEmpty());
}

void LlamaToolsTest::thinkingPayload_templateMode()
{
    // A GPT-OSS-style template honours reasoning_effort levels: they are
    // sent as-is with no budget, and "off" maps to "none".
    LlamaCppServerProps props;
    props.chat_template = QStringLiteral(
        "{% if reasoning_effort %}reasoning: {{ reasoning_effort }}{% endif %}");
    props.reasoningEffortLevels = {QStringLiteral("low"),
                                   QStringLiteral("medium"),
                                   QStringLiteral("high")};

    QJsonObject payload;
    ChatManager::addThinkingPayloadParams(payload, props, QStringLiteral("low"));
    QCOMPARE(payload.value("reasoning_effort").toString(),
             QStringLiteral("low"));
    QVERIFY(!payload.contains(QStringLiteral("thinking_budget_tokens")));
    QVERIFY(!payload.contains(QStringLiteral("chat_template_kwargs")));

    ChatManager::addThinkingPayloadParams(payload = {}, props,
                                          QStringLiteral("off"));
    QCOMPARE(payload.value("reasoning_effort").toString(),
             QStringLiteral("none"));
    QVERIFY(!payload.contains(QStringLiteral("thinking_budget_tokens")));

    ChatManager::addThinkingPayloadParams(payload = {}, props,
                                          QStringLiteral("default"));
    QVERIFY(payload.isEmpty());
}

void LlamaToolsTest::thinkingPayload_resolution()
{
    // Stored levels the active model's menu lacks (the model changed from a
    // budget-mode one) resolve to "default": nothing is sent, even though
    // the level names look plausible.
    LlamaCppServerProps props;
    props.chat_template = QStringLiteral(
        "{% if reasoning_effort %}reasoning: {{ reasoning_effort }}{% endif %}");
    props.reasoningEffortLevels = {QStringLiteral("low"),
                                   QStringLiteral("high")};

    QJsonObject payload;
    ChatManager::addThinkingPayloadParams(payload, props, QStringLiteral("max"));
    QVERIFY(payload.isEmpty());

    ChatManager::addThinkingPayloadParams(payload = {}, props,
                                          QStringLiteral("medium"));
    QVERIFY(payload.isEmpty());
}

void LlamaToolsTest::thinkingPayload_auxiliary()
{
    // Auxiliary requests disable thinking the way the template understands it.

    // A budget-mode template: the boolean kwarg only.
    QJsonObject payload;
    ChatManager::addAuxiliaryThinkingParams(payload, QStringLiteral(
        "{{ bos_token }}{% if enable_thinking %}think"));
    QCOMPARE(payload.value("chat_template_kwargs").toObject()
                 .value(QStringLiteral("enable_thinking")).toBool(),
             false);
    QVERIFY(!payload.contains(QStringLiteral("reasoning_effort")));

    // A Qwen4-style template exposes both kwargs: both must be turned off, or a
    // server-default reasoning_effort (presets.ini) survives and is rejected.
    ChatManager::addAuxiliaryThinkingParams(payload = {}, QStringLiteral(
        "{%- set enable_thinking = enable_thinking | default(none) -%}"
        "{%- set reasoning_effort = reasoning_effort | default(none) -%}"
        "{{- raise_exception('Unexpected reasoning effort ' ~ reasoning_effort) -}}"));
    QCOMPARE(payload.value("reasoning_effort").toString(),
             QStringLiteral("none"));
    QCOMPARE(payload.value("chat_template_kwargs").toObject()
                 .value(QStringLiteral("enable_thinking")).toBool(),
             false);

    // A reasoning_effort-only template: the OAI field only.
    ChatManager::addAuxiliaryThinkingParams(payload = {}, QStringLiteral(
        "{% if reasoning_effort %}reasoning: {{ reasoning_effort }}{% endif %}"));
    QCOMPARE(payload.value("reasoning_effort").toString(),
             QStringLiteral("none"));
    QVERIFY(!payload.contains(QStringLiteral("chat_template_kwargs")));

    // A template without any thinking kwarg: nothing is sent.
    ChatManager::addAuxiliaryThinkingParams(payload = {},
                                            QStringLiteral("{{ content }}"));
    QVERIFY(payload.isEmpty());
}

void LlamaToolsTest::htmlExport_conversationDocument()
{
    Message user;
    user.role = "user";
    user.content = "Hello";

    Message assistant;
    assistant.role = "assistant";
    assistant.content = "Hi!";

    const QString html = HtmlExporter::conversationHtml("My Chat", {user, assistant});
    QVERIFY2(html.startsWith("<!DOCTYPE html>"), qPrintable(html.left(100)));
    QVERIFY(html.contains(QStringLiteral("<title>My Chat</title>")));
    QVERIFY(html.contains(QStringLiteral("<style>")));
    // Theme colours were resolved to hex values, no token names left behind.
    QVERIFY(html.contains(QStringLiteral("background: #")));
    QVERIFY(!html.contains(QStringLiteral("Token_")));
    QVERIFY(html.contains(QStringLiteral("<div class=\"msg user\">")));
    QVERIFY(html.contains(QStringLiteral("<div class=\"msg assistant\">")));
    QVERIFY(html.contains(QStringLiteral("<p>Hello</p>")));
    QVERIFY(html.contains(QStringLiteral("<p>Hi!</p>")));
    // Tables get the chat renderer's alternating row shading.
    QVERIFY(html.contains(QStringLiteral("tbody tr:nth-child(odd)")));
}

void LlamaToolsTest::htmlExport_messageDocument()
{
    Message assistant;
    assistant.role = "assistant";
    assistant.content = QStringLiteral("**bold** and `inline code`");

    const QString html = HtmlExporter::messageHtml(assistant);
    // A complete, self-contained document (same frame and styling as the
    // conversation export, but no title heading)...
    QVERIFY2(html.startsWith("<!DOCTYPE html>"), qPrintable(html.left(100)));
    QVERIFY(html.contains(QStringLiteral("<style>")));
    QVERIFY(!html.contains(QStringLiteral("<h1>")));
    QVERIFY(!html.contains(QStringLiteral("Token_")));
    // ...holding only the one message's bubble.
    QVERIFY2(html.contains(QStringLiteral("<div class=\"msg assistant\">")),
             qPrintable(html));
    QVERIFY(html.contains(QStringLiteral("<strong>bold</strong>")));
    QVERIFY(html.contains(QStringLiteral("<code>inline code</code>")));
    QVERIFY(!html.contains(QStringLiteral("class=\"msg user\"")));

    // Messages without a bubble of their own (tool-call-only assistant)
    // export as nothing.
    Message toolOnly;
    toolOnly.role = "assistant";
    QJsonObject fn;
    fn[QStringLiteral("name")] = QStringLiteral("bash");
    fn[QStringLiteral("arguments")] = QStringLiteral("{\"command\":\"ls\"}");
    QJsonObject call;
    call[QStringLiteral("function")] = fn;
    QJsonArray calls;
    calls.append(call);
    QVariantMap extra;
    extra[QStringLiteral("tool_calls")] = calls;
    toolOnly.extra.append(extra);
    QVERIFY(HtmlExporter::messageHtml(toolOnly).isEmpty());
}

void LlamaToolsTest::htmlExport_userAssistant()
{
    Message user;
    user.role = "user";
    user.content = QStringLiteral("See [the docs](https://example.com) and note 1 < 2.");

    Message assistant;
    assistant.role = "assistant";
    assistant.content = QStringLiteral("**bold** and `inline code`\n\n- one\n- two");

    const QString userHtml = HtmlExporter::messageToHtml(user);
    QVERIFY2(userHtml.contains(QStringLiteral("<div class=\"msg user\">")), qPrintable(userHtml));
    QVERIFY2(userHtml.contains(QStringLiteral("<a href=\"https://example.com\">the docs</a>")),
             qPrintable(userHtml));
    // The literal < in the text is escaped, not a real element.
    QVERIFY(userHtml.contains(QStringLiteral("1 &lt; 2")));

    const QString assistantHtml = HtmlExporter::messageToHtml(assistant);
    QVERIFY2(assistantHtml.contains(QStringLiteral("<strong>bold</strong>")),
             qPrintable(assistantHtml));
    QVERIFY2(assistantHtml.contains(QStringLiteral("<code>inline code</code>")),
             qPrintable(assistantHtml));
    QVERIFY2(assistantHtml.contains(QStringLiteral("<li>one</li>")), qPrintable(assistantHtml));
}

void LlamaToolsTest::htmlExport_codeBlockHighlighted()
{
    Message assistant;
    assistant.role = "assistant";
    assistant.content = QStringLiteral("```cpp\nint main() { return 0; }\n```");

    const QString html = HtmlExporter::messageToHtml(assistant);
    QVERIFY2(html.contains(QStringLiteral("<pre><code>")), qPrintable(html));
    // The C++ definition produced coloured runs (the keyword "int" at least).
    QVERIFY2(html.contains(QStringLiteral("<span style=\"color:#")), qPrintable(html));
    // The runs may be split across spans, so check the pieces.
    QVERIFY2(html.contains(QStringLiteral("int")), qPrintable(html));
    QVERIFY2(html.contains(QStringLiteral("return")), qPrintable(html));
    QVERIFY2(html.contains(QStringLiteral("0;")), qPrintable(html));

    // An untagged block is plain escaped text, no spans.
    Message plain;
    plain.role = "assistant";
    plain.content = QStringLiteral("```\na < b && c > d\n```");
    const QString plainHtml = HtmlExporter::messageToHtml(plain);
    QVERIFY2(plainHtml.contains(QStringLiteral("a &lt; b &amp;&amp; c &gt; d")),
             qPrintable(plainHtml));
    QVERIFY(!plainHtml.contains(QStringLiteral("<span")));
}

void LlamaToolsTest::htmlExport_toolCall()
{
    Message toolMsg;
    toolMsg.role = "tool";

    QJsonObject fn;
    fn[QStringLiteral("name")] = QStringLiteral("bash");
    fn[QStringLiteral("arguments")] = QStringLiteral("{\"command\":\"ls -la\"}");
    QJsonObject call;
    call[QStringLiteral("function")] = fn;
    QJsonArray calls;
    calls.append(call);

    QVariantMap callExtra;
    callExtra[QStringLiteral("tool_calls")] = calls;
    toolMsg.extra.append(callExtra);

    QJsonObject result;
    result[QStringLiteral("content")] = QStringLiteral("total 0\n");
    QVariantMap resultExtra;
    resultExtra[QStringLiteral("tool_result")] = result;
    resultExtra[QStringLiteral("tool_status")] = QStringLiteral("success");
    toolMsg.extra.append(resultExtra);

    const QString html = HtmlExporter::messageToHtml(toolMsg);
    QVERIFY2(html.contains(QStringLiteral("<div class=\"msg tool\">")), qPrintable(html));
    // one-line summary of the bash tool (backticks as <code>), plus the status
    QVERIFY2(html.contains(QStringLiteral("<code>ls -la</code>")), qPrintable(html));
    QVERIFY(html.contains(QStringLiteral("(success)")));
    QVERIFY(html.contains(QStringLiteral("<strong>Arguments</strong>")));
    // JSON quotes are HTML-escaped inside the code block.
    QVERIFY2(html.contains(QStringLiteral("&quot;command&quot;")), qPrintable(html));
    QVERIFY(html.contains(QStringLiteral("<strong>Result</strong>")));
    QVERIFY(html.contains(QStringLiteral("total 0")));
    QVERIFY(html.contains(QStringLiteral("</details>")));

    // A tool message without a call exports as nothing, and a tool-call-only
    // assistant message renders through the tool bubble.
    Message emptyTool;
    emptyTool.role = "tool";
    QVERIFY(HtmlExporter::messageToHtml(emptyTool).isEmpty());

    Message assistant;
    assistant.role = "assistant";
    assistant.content = QString();
    QVariantMap assistantExtra;
    assistantExtra[QStringLiteral("tool_calls")] = calls;
    assistant.extra.append(assistantExtra);
    QVERIFY(HtmlExporter::messageToHtml(assistant).isEmpty());
}

void LlamaToolsTest::htmlExport_embedsCachedDiagrams()
{
    const QString source = QStringLiteral("flowchart LR\n  A[Start] --> B[End]");
    Message assistant;
    assistant.role = "assistant";
    assistant.content
        = QStringLiteral("```mermaid\n%1\n```\n\nInline $e^2$ here.").arg(source);

    const QByteArray svg = QByteArray("<svg xmlns=\"http://www.w3.org/2000/svg\">cached</svg>");
    const QString b64 = QString::fromLatin1(svg.toBase64());

    QVariantMap entry;
    entry[QStringLiteral("type")] = QStringLiteral("diagram");
    entry[QStringLiteral("key")] = MarkdownRenderer::mermaidDiagramKey(source);
    entry[QStringLiteral("svg")] = b64;
    assistant.extra.append(entry);

    QVariantMap mathEntry;
    mathEntry[QStringLiteral("type")] = QStringLiteral("diagram");
    mathEntry[QStringLiteral("key")] = MarkdownRenderer::katexDiagramKey(QStringLiteral("e^2"), false);
    mathEntry[QStringLiteral("svg")] = b64;
    assistant.extra.append(mathEntry);

    const QString html = HtmlExporter::messageToHtml(assistant);
    // The cached mermaid block becomes a section with a base64 image and the
    // source below it...
    QVERIFY2(html.contains(QStringLiteral("<summary>Mermaid diagram</summary>")),
             qPrintable(html));
    QVERIFY2(html.contains(QStringLiteral("data:image/svg+xml;base64,") + b64),
             qPrintable(html));
    // The source below the image: syntax highlighting may split it across
    // <span> runs (a Mermaid definition installed in the KDE data dir does),
    // so check the tag-stripped text.
    QString sourceText = html;
    sourceText.remove(QRegularExpression(QStringLiteral("<[^>]*>")));
    QVERIFY2(sourceText.contains(QStringLiteral("A[Start]")), qPrintable(html));
    QVERIFY2(sourceText.contains(QStringLiteral("--&gt; B[End]")), qPrintable(html));
    // ...and the cached math span an inline image, aligned like the chat
    // view (re-boxed SVGs pin to the line bottom, display math is centred).
    QVERIFY2(html.contains(QStringLiteral("<img class=\"math\" src=\"data:image/svg+xml;base64,")),
             qPrintable(html));

    // Display math gets the centred block variant. Mixed with inline math in
    // the same message: the display pass must not leave a $...$ that the
    // inline pass matches inside the generated markup.
    QVariantMap displayEntry;
    displayEntry[QStringLiteral("type")] = QStringLiteral("diagram");
    displayEntry[QStringLiteral("key")]
        = MarkdownRenderer::katexDiagramKey(QStringLiteral("e^2"), true);
    displayEntry[QStringLiteral("svg")] = b64;
    assistant.extra.append(displayEntry);
    Message displayMsg = assistant;
    displayMsg.content = QStringLiteral("And $$e^2$$ overall, like $e^2$ inline.");
    const QString displayHtml = HtmlExporter::messageToHtml(displayMsg);
    QVERIFY2(displayHtml.contains(QStringLiteral("<img class=\"math display\"")),
             qPrintable(displayHtml));
    QVERIFY2(displayHtml.contains(QStringLiteral("<img class=\"math\" src=")),
             qPrintable(displayHtml));
    // No escaped img tags (that is what a corrupted attribute looks like).
    QVERIFY(!displayHtml.contains(QLatin1String("&lt;img")));

    // User messages carry their diagram SVGs too.
    Message user;
    user.role = "user";
    user.content = QStringLiteral("Look: $e^2$");
    user.extra.append(mathEntry);
    const QString userHtml = HtmlExporter::messageToHtml(user);
    QVERIFY2(userHtml.contains(QStringLiteral("<img class=\"math\" src=\"data:image/svg+xml;base64,")),
             qPrintable(userHtml));
}

void LlamaToolsTest::htmlExport_thinkingSection()
{
    Message assistant;
    assistant.role = "assistant";
    assistant.reasoning = QStringLiteral("let me think");
    assistant.content = QStringLiteral("The answer is 42.");

    const QString html = HtmlExporter::messageToHtml(assistant);
    // The thinking becomes a collapsible <details> section whose summary is
    // not wrapped in a <p> (not valid phrasing content).
    QVERIFY2(html.contains(QStringLiteral("<summary>Thought</summary>")), qPrintable(html));
    QVERIFY(html.contains(QStringLiteral("let me think")));
    QVERIFY(html.contains(QStringLiteral("The answer is 42.")));
    QVERIFY(!html.contains(QStringLiteral("<summary><p>")));
}

void LlamaToolsTest::projectInstructions_candidatePriority()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const Utils::FilePath root = Utils::FilePath::fromString(dir.path());
    writeTextFile(root.pathAppended("AGENTS.md").path(), "agents");
    writeTextFile(root.pathAppended("CLAUDE.md").path(), "claude");

    // AGENTS.md wins over CLAUDE.md in the same directory...
    QCOMPARE(findProjectInstructionsFile(root).fileName(), QString("AGENTS.md"));
    // ...and CLAUDE.md is the fallback once AGENTS.md is gone.
    QFile agentsFile(root.pathAppended("AGENTS.md").path());
    QVERIFY(agentsFile.remove());
    QCOMPARE(findProjectInstructionsFile(root).fileName(), QString("CLAUDE.md"));
    // No candidate at all: empty path.
    QFile claudeFile(root.pathAppended("CLAUDE.md").path());
    QVERIFY(claudeFile.remove());
    QVERIFY(findProjectInstructionsFile(root).isEmpty());
}

void LlamaToolsTest::projectInstructions_walksToGitRoot()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const Utils::FilePath root = Utils::FilePath::fromString(dir.path());
    // The project is a subdirectory of the repo; the instructions live at
    // the repo root.
    QVERIFY(QDir(root.path()).mkdir(QStringLiteral(".git")));
    writeTextFile(root.pathAppended("AGENTS.md").path(), "root instructions");
    const Utils::FilePath project = root.pathAppended("sub").pathAppended("proj");
    QVERIFY(QDir().mkpath(project.path()));

    QCOMPARE(findProjectInstructionsFile(project), root.pathAppended("AGENTS.md"));
}

void LlamaToolsTest::projectInstructions_stopsAtGitRoot()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const Utils::FilePath outer = Utils::FilePath::fromString(dir.path());
    // An instructions file above the git root must not be picked up (in a
    // real check-out that would be e.g. $HOME/AGENTS.md).
    writeTextFile(outer.pathAppended("AGENTS.md").path(), "outer");
    const Utils::FilePath repo = outer.pathAppended("repo");
    QVERIFY(QDir().mkpath(repo.path()));
    QVERIFY(QDir(repo.path()).mkdir(QStringLiteral(".git")));
    const Utils::FilePath project = repo.pathAppended("sub");
    QVERIFY(QDir().mkpath(project.path()));

    QVERIFY(findProjectInstructionsFile(project).isEmpty());
}

void LlamaToolsTest::projectInstructions_noGitOnlyProjectDir()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const Utils::FilePath outer = Utils::FilePath::fromString(dir.path());
    writeTextFile(outer.pathAppended("AGENTS.md").path(), "outer");
    const Utils::FilePath project = outer.pathAppended("proj");
    QVERIFY(QDir().mkpath(project.path()));

    // Without a git root only the project directory itself is searched.
    QVERIFY(findProjectInstructionsFile(project).isEmpty());
    writeTextFile(project.pathAppended("CLAUDE.md").path(), "inner");
    QCOMPARE(findProjectInstructionsFile(project), project.pathAppended("CLAUDE.md"));
}

void LlamaToolsTest::projectInstructions_content()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const Utils::FilePath root = Utils::FilePath::fromString(dir.path());
    // BOM must be stripped from the loaded content.
    writeTextFile(root.pathAppended("AGENTS.md").path(),
                  QString(QChar(0xFEFF)) + QStringLiteral("Use tabs.\n"));

    const QString text = loadProjectInstructions(root);
    QVERIFY2(text.startsWith(QStringLiteral("Project instructions from ")),
             qPrintable(text));
    QVERIFY2(text.contains(QStringLiteral("AGENTS.md")), qPrintable(text));
    QVERIFY2(text.endsWith(QStringLiteral("Use tabs.\n")), qPrintable(text));
    QVERIFY(!text.contains(QChar(0xFEFF)));

    // An empty (or whitespace-only) file yields no instructions at all.
    writeTextFile(root.pathAppended("AGENTS.md").path(), QStringLiteral("  \n"));
    QVERIFY(loadProjectInstructions(root).isEmpty());
}

void LlamaToolsTest::projectInstructions_truncation()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const Utils::FilePath root = Utils::FilePath::fromString(dir.path());
    // Multi-byte content: the 32 KB cut must land on a character boundary.
    const QString content = QStringLiteral("é").repeated(20000); // 40 KB
    writeTextFile(root.pathAppended("AGENTS.md").path(), content);

    const QString text = loadProjectInstructions(root);
    QVERIFY2(text.contains(QStringLiteral("[... truncated ...]")), qPrintable(text));
    // The truncated body (after the header line) is valid UTF-8 (fromUtf8
    // would insert U+FFFD for a split sequence).
    QVERIFY(!text.contains(QChar(0xFFFD)));
    QByteArray body = text.mid(text.indexOf(QLatin1Char('\n')) + 1).toUtf8();
    const QByteArray marker = QStringLiteral("\n\n[... truncated ...]").toUtf8();
    QVERIFY(body.endsWith(marker));
    body.chop(marker.size());
    // The cut lands exactly on a character boundary (32768 bytes = 16384 x
    // é): nothing beyond the cap is dropped, nothing of it kept.
    QCOMPARE(body.size(), 32 * 1024);
    const QByteArray expected = QByteArray::fromHex(QByteArray("c3a9")).repeated(16384);
    QCOMPARE(body, expected);

    // A cut on an ASCII boundary must not eat the last byte either.
    const QString ascii = QStringLiteral("a").repeated(40000);
    writeTextFile(root.pathAppended("AGENTS.md").path(), ascii);
    const QString asciiText = loadProjectInstructions(root);
    QVERIFY(asciiText.contains(QStringLiteral("[... truncated ...]")));
    body = asciiText.mid(asciiText.indexOf(QLatin1Char('\n')) + 1).toUtf8();
    QVERIFY(body.endsWith(marker));
    body.chop(marker.size());
    QCOMPARE(body.size(), 32 * 1024);
}

// Restores the global skill settings (and clears the scan cache) when the
// scope is left, even when a failing assertion returns early from the test.
class SkillsTestEnv
{
public:
    SkillsTestEnv()
        : m_dirs(settings().skillsDirectories()),
          m_disabled(settings().disabledSkillsList())
    {
    }

    ~SkillsTestEnv()
    {
        settings().skillsDirectories.setValue(m_dirs);
        settings().disabledSkillsList.setValue(m_disabled);
        Skills::clearCache();
    }

private:
    QStringList m_dirs;
    QStringList m_disabled;
};

// (no assertions in here: QtTest macros expand to a bare return, which is
// not allowed in a non-void function)
QString makeSkillFile(const QString &dir, const QString &relPath, const QString &content)
{
    const QString path = dir + QLatin1Char('/') + relPath;
    QDir().mkpath(QFileInfo(path).absolutePath());
    writeTextFile(path, content);
    return path;
}

void LlamaToolsTest::skills_scanBasic()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    makeSkillFile(dir.path(),
                  QStringLiteral("pdf-tools/SKILL.md"),
                  QStringLiteral("---\nname: pdf-tools\ndescription: Extract text from PDFs.\n"
                                 "---\n\n# PDF tools\n\nBody text."));

    const SkillScanResult result = Skills::scan({dir.path()});
    // (first() on an empty list would crash - guard the message)
    QVERIFY2(result.diagnostics.isEmpty(),
             result.diagnostics.isEmpty() ? "" : qPrintable(result.diagnostics.first().message));
    QCOMPARE(result.skills.size(), 1);
    const Skill &skill = result.skills.first();
    QCOMPARE(skill.name, QStringLiteral("pdf-tools"));
    QCOMPARE(skill.description, QStringLiteral("Extract text from PDFs."));
    QCOMPARE(skill.baseDir,
             QFileInfo(dir.path() + QStringLiteral("/pdf-tools")).canonicalFilePath());
    QVERIFY(skill.filePath.endsWith(QStringLiteral("/SKILL.md")));
    QCOMPARE(skill.content, QStringLiteral("# PDF tools\n\nBody text."));
    QVERIFY(!skill.disableModelInvocation);
}

void LlamaToolsTest::skills_scanNestedAndRootFiles()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    makeSkillFile(dir.path(),
                  QStringLiteral("a/deep/SKILL.md"),
                  QStringLiteral("---\nname: deep\ndescription: Nested skill.\n---\nBody"));
    // Bare root-level Markdown with a description is a skill, the name
    // falling back to the file name.
    makeSkillFile(dir.path(),
                  QStringLiteral("root-skill.md"),
                  QStringLiteral("---\ndescription: A root level skill.\n---\nBody"));
    // No frontmatter description - not a skill, skipped silently.
    makeSkillFile(dir.path(), QStringLiteral("plain.md"), QStringLiteral("Just notes."));

    const SkillScanResult result = Skills::scan({dir.path()});
    QVERIFY2(result.diagnostics.isEmpty(),
             result.diagnostics.isEmpty() ? "" : qPrintable(result.diagnostics.first().message));
    QCOMPARE(result.skills.size(), 2);
    QStringList names;
    for (const Skill &skill : result.skills)
        names << skill.name;
    QVERIFY(names.contains(QStringLiteral("deep")));
    QVERIFY(names.contains(QStringLiteral("root-skill")));
}

void LlamaToolsTest::skills_scanSkillRootStopsRecursion()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    makeSkillFile(dir.path(),
                  QStringLiteral("outer/SKILL.md"),
                  QStringLiteral("---\nname: outer\ndescription: Outer skill.\n---\nBody"));
    // Inside a skill root - must not be picked up.
    makeSkillFile(dir.path(),
                  QStringLiteral("outer/inner/SKILL.md"),
                  QStringLiteral("---\nname: inner\ndescription: Inner skill.\n---\nBody"));

    const SkillScanResult result = Skills::scan({dir.path()});
    QVERIFY(result.diagnostics.isEmpty());
    QCOMPARE(result.skills.size(), 1);
    QCOMPARE(result.skills.first().name, QStringLiteral("outer"));
}

void LlamaToolsTest::skills_scanValidationAndCollisions()
{
    QTemporaryDir dir1;
    QTemporaryDir dir2;
    QVERIFY(dir1.isValid() && dir2.isValid());
    // Invalid name (uppercase + underscore) - skipped with a diagnostic.
    makeSkillFile(dir1.path(),
                  QStringLiteral("bad-name/SKILL.md"),
                  QStringLiteral("---\nname: Bad_Name\ndescription: Bad name.\n---\nBody"));
    // Declared skill without a description - skipped with a diagnostic.
    makeSkillFile(dir2.path(),
                  QStringLiteral("no-desc/SKILL.md"),
                  QStringLiteral("---\nname: no-desc\n---\nBody"));
    // Name collision - the first discovered skill wins.
    makeSkillFile(dir1.path(),
                  QStringLiteral("dup/SKILL.md"),
                  QStringLiteral("---\nname: dup\ndescription: First.\n---\nBody"));
    makeSkillFile(dir2.path(),
                  QStringLiteral("dup/SKILL.md"),
                  QStringLiteral("---\nname: dup\ndescription: Second.\n---\nBody"));
    // Name does not match its directory - kept, but flagged (like pi).
    makeSkillFile(dir2.path(),
                  QStringLiteral("mismatch/SKILL.md"),
                  QStringLiteral("---\nname: other\ndescription: Mismatch.\n---\nBody"));

    const SkillScanResult result = Skills::scan({dir1.path(), dir2.path()});
    QCOMPARE(result.skills.size(), 2);
    const Skill *dup = nullptr;
    const Skill *other = nullptr;
    for (const Skill &skill : result.skills) {
        if (skill.name == QStringLiteral("dup"))
            dup = &skill;
        else if (skill.name == QStringLiteral("other"))
            other = &skill;
    }
    QVERIFY(dup && other);
    QCOMPARE(dup->description, QStringLiteral("First."));
    // Two invalid files + one collision + one name/directory mismatch.
    QCOMPARE(result.diagnostics.size(), 4);
    bool sawMismatch = false;
    for (const SkillDiagnostic &d : result.diagnostics)
        if (d.message.contains(QLatin1String("does not match")))
            sawMismatch = true;
    QVERIFY(sawMismatch);
}

void LlamaToolsTest::skills_scanDisableModelInvocation()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    makeSkillFile(dir.path(),
                  QStringLiteral("hidden/SKILL.md"),
                  QStringLiteral("---\nname: hidden\ndescription: Explicit only.\n"
                                 "disable-model-invocation: true\n---\nBody"));

    const SkillScanResult result = Skills::scan({dir.path()});
    QVERIFY(result.diagnostics.isEmpty());
    QCOMPARE(result.skills.size(), 1);
    QVERIFY(result.skills.first().disableModelInvocation);
}

void LlamaToolsTest::skills_formatForPrompt()
{
    QCOMPARE(Skills::formatForPrompt({}), QString());

    Skill skill;
    skill.name = QStringLiteral("demo");
    skill.description = QStringLiteral("Handle <files> & \"stuff\"");
    skill.filePath = QStringLiteral("/tmp/skills/demo/SKILL.md");

    const QString prompt = Skills::formatForPrompt({skill});
    QVERIFY(prompt.contains(QStringLiteral("<available_skills>")));
    QVERIFY(prompt.contains(QStringLiteral("</available_skills>")));
    QVERIFY(prompt.contains(QStringLiteral("<name>demo</name>")));
    // XML-escaped description.
    QVERIFY(prompt.contains(QStringLiteral("&lt;files&gt; &amp; &quot;stuff&quot;")));
    QVERIFY(!prompt.contains(QStringLiteral("<files>")));
    // The skill tool (not read_file) loads the skill, so the list carries
    // no location.
    QVERIFY(prompt.contains(QStringLiteral("skill tool")));
    QVERIFY(!prompt.contains(QStringLiteral("read_file")));
    QVERIFY(!prompt.contains(QStringLiteral("<location>")));
}

void LlamaToolsTest::skills_enabledSkillsFiltering()
{
    const SkillsTestEnv env;
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString p1 = makeSkillFile(dir.path(),
                                     QStringLiteral("one/SKILL.md"),
                                     QStringLiteral("---\nname: one\ndescription: First.\n---\nB"));
    const QString p2 = makeSkillFile(dir.path(),
                                     QStringLiteral("two/SKILL.md"),
                                     QStringLiteral("---\nname: two\ndescription: Second.\n---\nB"));

    settings().skillsDirectories.setValue({dir.path()});
    settings().disabledSkillsList.setValue({QFileInfo(p2).canonicalFilePath()});
    Skills::clearCache();

    const QVector<Skill> enabled = Skills::enabledSkills();
    QCOMPARE(enabled.size(), 1);
    QCOMPARE(enabled.first().name, QStringLiteral("one"));

    // The disabled list is re-read on every call (only the scan is cached).
    settings().disabledSkillsList.setValue(QStringList());
    QCOMPARE(Skills::enabledSkills().size(), 2);
}

void LlamaToolsTest::skillTool_loadsSkill()
{
    const SkillsTestEnv env;
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    makeSkillFile(dir.path(),
                  QStringLiteral("gerrit-diff/SKILL.md"),
                  QStringLiteral("---\nname: gerrit-diff\ndescription: Fetch diffs.\n---\n\n"
                                 "# Gerrit Diff\n\nRun the script.\n"));
    // Accompanying files the model should be told about.
    makeSkillFile(dir.path(), QStringLiteral("gerrit-diff/scripts/fetch.py"), "print(1)");
    makeSkillFile(dir.path(), QStringLiteral("gerrit-diff/references/notes.md"), "notes");
    // A dot directory must not be listed.
    makeSkillFile(dir.path(), QStringLiteral("gerrit-diff/.git/config"), "x");

    settings().skillsDirectories.setValue({dir.path()});
    Skills::clearCache();

    QJsonObject args;
    args[QStringLiteral("name")] = QStringLiteral("gerrit-diff");
    auto [output, ok] = runTool<Tools::SkillTool>(args);
    QVERIFY2(ok, qPrintable(output));
    QVERIFY(output.contains(QStringLiteral("<skill_content name=\"gerrit-diff\">")));
    QVERIFY(output.contains(QStringLiteral("# Gerrit Diff")));
    QVERIFY(output.contains(QStringLiteral("Run the script.")));
    // The frontmatter is not part of the content.
    QVERIFY(!output.contains(QStringLiteral("description: Fetch diffs")));
    const QString baseDir = QFileInfo(dir.path() + QStringLiteral("/gerrit-diff")).canonicalFilePath();
    QVERIFY(output.contains(QString::fromLatin1("Base directory for this skill: ") + baseDir));
    // Sampled file list, relative paths, SKILL.md and dot files excluded.
    QVERIFY(output.contains(QStringLiteral("<skill_files>")));
    QVERIFY(output.contains(QStringLiteral("<file>references/notes.md</file>")));
    QVERIFY(output.contains(QStringLiteral("<file>scripts/fetch.py</file>")));
    QVERIFY(!output.contains(QStringLiteral("SKILL.md</file>")));
    QVERIFY(!output.contains(QStringLiteral(".git")));
    QVERIFY(output.contains(QStringLiteral("</skill_content>")));

    // A skill disabled in the settings is still loadable by explicit name.
    settings().disabledSkillsList.setValue({QFileInfo(dir.path() + "/gerrit-diff/SKILL.md").canonicalFilePath()});
    auto [disabledOutput, disabledOk] = runTool<Tools::SkillTool>(args);
    QVERIFY2(disabledOk, qPrintable(disabledOutput));
    QVERIFY(disabledOutput.contains(QStringLiteral("<skill_content")));
}

void LlamaToolsTest::skillTool_truncatesLongContent()
{
    const SkillsTestEnv env;
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString body = QStringLiteral("x").repeated(40 * 1024);
    makeSkillFile(dir.path(),
                  QStringLiteral("big/SKILL.md"),
                  QStringLiteral("---\nname: big\ndescription: Big skill.\n---\n") + body);

    settings().skillsDirectories.setValue({dir.path()});
    Skills::clearCache();

    QJsonObject args;
    args[QStringLiteral("name")] = QStringLiteral("big");
    auto [output, ok] = runTool<Tools::SkillTool>(args);
    QVERIFY2(ok, qPrintable(output));
    // Capped like project instructions, with a notice.
    QVERIFY(output.contains(QStringLiteral("[... truncated ...]")));
    QVERIFY(output.length() < 40 * 1024);
}

void LlamaToolsTest::skillTool_unknownSkill()
{
    const SkillsTestEnv env;
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    makeSkillFile(dir.path(),
                  QStringLiteral("one/SKILL.md"),
                  QStringLiteral("---\nname: one\ndescription: First.\n---\nB"));
    makeSkillFile(dir.path(),
                  QStringLiteral("two/SKILL.md"),
                  QStringLiteral("---\nname: two\ndescription: Second.\n---\nB"));

    settings().skillsDirectories.setValue({dir.path()});
    Skills::clearCache();

    QJsonObject args;
    args[QStringLiteral("name")] = QStringLiteral("nope");
    auto [output, ok] = runTool<Tools::SkillTool>(args);
    QVERIFY(!ok);
    QVERIFY(output.contains(QStringLiteral("nope")));
    // The available names are listed to steer the model back on track.
    QVERIFY(output.contains(QStringLiteral("one")));
    QVERIFY(output.contains(QStringLiteral("two")));

    // Missing name argument.
    auto [emptyOutput, emptyOk] = runTool<Tools::SkillTool>(QJsonObject());
    QVERIFY(!emptyOk);
}

// ============================================================================
// ReadFileTool limits
// ============================================================================

void LlamaToolsTest::readfile_rangeContinuationHint()
{
    QStringList lines;
    for (int i = 1; i <= 300; ++i)
        lines << QStringLiteral("line%1").arg(i);
    writeTextFile(gTempDir->path() + "/hint.txt", lines.join(QStringLiteral("\n")));

    QJsonObject args;
    args[QStringLiteral("file_path")] = QStringLiteral("hint.txt");
    args[QStringLiteral("first_line")] = 1;
    args[QStringLiteral("last_line_inclusive")] = 300;
    auto [output, ok] = runTool<Tools::ReadFileTool>(args);
    QVERIFY(ok);
    QVERIFY(output.contains(QStringLiteral("line1")));
    QVERIFY(output.contains(QStringLiteral("line250")));
    QVERIFY(!output.contains(QStringLiteral("line251")));
    // Actionable continuation hint instead of a silent cut.
    QVERIFY(output.contains(QStringLiteral("[Showing lines 1-250 of 300.")));
    QVERIFY(output.contains(QStringLiteral("first_line=251")));
}

void LlamaToolsTest::readfile_detailsMarkdown()
{
    const Tools::ReadFileTool tool;

    // The file content is fenced with the language derived from the suffix.
    QJsonObject args;
    args[QStringLiteral("file_path")] = QStringLiteral("README.md");
    args[QStringLiteral("first_line")] = 1;
    args[QStringLiteral("last_line_inclusive")] = 3;
    const QString md = tool.detailsMarkdown(args, QStringLiteral("# Title\n\nSome text"), true);
    QVERIFY(md.startsWith(QStringLiteral("```markdown\n# Title")));
    QVERIFY(md.endsWith(QStringLiteral("\n```")));

    // The continuation hint is not part of the file and stays outside the
    // code fence.
    const QString truncated = QStringLiteral("line1\nline2\n\n[Showing lines 1-2 of 10. "
                                             "Continue with first_line=3, last_line_inclusive=251.]");
    const QString md2 = tool.detailsMarkdown(args, truncated, true);
    const int fenceClose = md2.lastIndexOf(QStringLiteral("```"));
    QVERIFY(fenceClose > 0);
    QVERIFY(!md2.left(fenceClose).contains(QStringLiteral("[Showing lines ")));
    // The hint must start on its own line right after the closing fence, so
    // the fence is a valid closing fence and the block renders closed.
    QCOMPARE(md2.mid(fenceClose + 3),
             QStringLiteral("\n[Showing lines 1-2 of 10. "
                            "Continue with first_line=3, last_line_inclusive=251.]"));

    // Unmapped suffixes fall back to "text"; failures show the raw error.
    QJsonObject binArgs;
    binArgs[QStringLiteral("file_path")] = QStringLiteral("data.bin");
    QVERIFY(tool.detailsMarkdown(binArgs, QStringLiteral("x"), true)
                .startsWith(QStringLiteral("```text\nx")));
    QCOMPARE(tool.detailsMarkdown(args, QStringLiteral("File \"README.md\" does not exist."), false),
             QStringLiteral("File \"README.md\" does not exist."));
    QCOMPARE(tool.detailsMarkdown(args, QString(), true), QString());
}

void LlamaToolsTest::readfile_wholeFileCap()
{
    QStringList lines;
    for (int i = 1; i <= 3000; ++i)
        lines << QStringLiteral("line%1").arg(i);
    writeTextFile(gTempDir->path() + "/big.txt", lines.join(QStringLiteral("\n")));

    QJsonObject args;
    args[QStringLiteral("file_path")] = QStringLiteral("big.txt");
    args[QStringLiteral("first_line")] = 1;
    args[QStringLiteral("last_line_inclusive")] = 3000;
    args[QStringLiteral("should_read_entire_file")] = true;
    auto [output, ok] = runTool<Tools::ReadFileTool>(args);
    QVERIFY(ok);
    QVERIFY(output.contains(QStringLiteral("line2000")));
    QVERIFY(!output.contains(QStringLiteral("line2001")));
    QVERIFY(output.contains(QStringLiteral("[Showing lines 1-2000 of 3000.")));
    QVERIFY(output.contains(QStringLiteral("first_line=2001")));
}

void LlamaToolsTest::readfile_byteCap()
{
    // 60 lines of 1000 bytes: past the 50 KB cap.
    const QString bigLine(1000, QLatin1Char('x'));
    QString content;
    for (int i = 0; i < 60; ++i)
        content += (i > 0 ? QStringLiteral("\n") : QString()) + bigLine;
    writeTextFile(gTempDir->path() + "/wide.txt", content);

    QJsonObject args;
    args[QStringLiteral("file_path")] = QStringLiteral("wide.txt");
    args[QStringLiteral("first_line")] = 1;
    args[QStringLiteral("last_line_inclusive")] = 60;
    args[QStringLiteral("should_read_entire_file")] = true;
    auto [output, ok] = runTool<Tools::ReadFileTool>(args);
    QVERIFY(ok);
    QVERIFY(output.contains(QStringLiteral("50 KB limit reached")));
    // 51 lines fit (51 x 1001 bytes), the 52nd does not.
    QVERIFY(output.contains(QStringLiteral("first_line=52")));
}

void LlamaToolsTest::readfile_emptyFile()
{
    // A 0-byte file is a legitimate empty result, not a byte-cap error.
    writeTextFile(gTempDir->path() + "/empty.txt", {});

    QJsonObject args;
    args[QStringLiteral("file_path")] = QStringLiteral("empty.txt");
    args[QStringLiteral("first_line")] = 1;
    args[QStringLiteral("last_line_inclusive")] = 1;
    args[QStringLiteral("should_read_entire_file")] = true;
    auto [output, ok] = runTool<Tools::ReadFileTool>(args);
    QVERIFY(ok);
    QCOMPARE(output, QString());

    // ... and so is a slice covering only empty lines (with the usual
    // continuation hint, since more lines follow).
    writeTextFile(gTempDir->path() + "/blanklines.txt", QStringLiteral("\n\n"));
    args[QStringLiteral("file_path")] = QStringLiteral("blanklines.txt");
    args[QStringLiteral("last_line_inclusive")] = 1;
    args[QStringLiteral("should_read_entire_file")] = false;
    std::tie(output, ok) = runTool<Tools::ReadFileTool>(args);
    QVERIFY(ok);
    QVERIFY(output.trimmed().startsWith(QStringLiteral("[Showing lines 1-1 of 3.")));
    QVERIFY(!output.contains(QStringLiteral("limit")));
}

void LlamaToolsTest::readfile_imageAttachment()
{
    // A minimal 1x1 transparent PNG.
    const QByteArray png = QByteArray::fromHex(
        "89504E470D0A1A0A0000000D49484452000000010000000108060000001F15C489"
        "0000000D49444154789C62000100000500010D0A2DB40000000049454E44AE426082");
    QVERIFY(!png.isEmpty());
    const QString path = gTempDir->path() + "/pixel.png";
    {
        QFile f(path);
        QVERIFY(f.open(QFile::WriteOnly));
        f.write(png);
    }

    QJsonObject args;
    args[QStringLiteral("file_path")] = QStringLiteral("pixel.png");
    args[QStringLiteral("first_line")] = 1;
    args[QStringLiteral("last_line_inclusive")] = 1;
    auto [output, ok] = runTool<Tools::ReadFileTool>(args);
    QVERIFY2(ok, qPrintable(output));
    // The result carries the image as a data URL behind the markers.
    QVERIFY(output.contains(QStringLiteral("[[llama:image]]")));
    QVERIFY(output.contains(QStringLiteral("data:image/png;base64,")));

    QString text;
    QString dataUrl;
    QVERIFY2(splitToolResultImage(output, text, dataUrl), qPrintable(output));
    QVERIFY(text.contains(QStringLiteral("Image file")));
    QVERIFY(text.contains(QStringLiteral("image/png")));
    QCOMPARE(dataUrl,
             QStringLiteral("data:image/png;base64,") + QString::fromLatin1(png.toBase64()));
}

void LlamaToolsTest::readfile_imageTooLarge()
{
    // 10 MB + 1 of JPEG magic + padding: past the image read limit.
    const QString path = gTempDir->path() + "/huge.jpg";
    {
        QFile f(path);
        QVERIFY(f.open(QFile::WriteOnly));
        f.write(QByteArray::fromHex("FFD8FF"));
        f.write(QByteArray(10 * 1024 * 1024, 0));
    }

    QJsonObject args;
    args[QStringLiteral("file_path")] = QStringLiteral("huge.jpg");
    auto [output, ok] = runTool<Tools::ReadFileTool>(args);
    QVERIFY(!ok);
    QVERIFY(output.contains(QStringLiteral("10 MB read limit")));
}

void LlamaToolsTest::toolImage_wrapSplitRoundTrip()
{
    const QString wrapped = toolResultWithImage(QStringLiteral("hello"),
                                                 QStringLiteral("data:image/png;base64,AAA="));
    QString text;
    QString url;
    QVERIFY(splitToolResultImage(wrapped, text, url));
    QCOMPARE(text, QString("hello"));
    QCOMPARE(url, QString("data:image/png;base64,AAA="));

    // An empty text part is fine (the markers delimit the base64 data URL).
    const QString wrappedNoText =
            toolResultWithImage(QString(), QStringLiteral("data:image/jpeg;base64,BBB="));
    QVERIFY(splitToolResultImage(wrappedNoText, text, url));
    QCOMPARE(text, QString());
    QCOMPARE(url, QString("data:image/jpeg;base64,BBB="));

    // Plain results are left alone.
    QVERIFY(!splitToolResultImage(QStringLiteral("plain output"), text, url));
    // A marker without a data URL payload is not an image attachment.
    QVERIFY(!splitToolResultImage(QStringLiteral("[[llama:image]]not-a-url[[/llama:image]]"),
                                  text,
                                  url));
}

void LlamaToolsTest::toolImage_textFromContentParts()
{
    // Plain string content.
    QCOMPARE(toolResultText(QJsonValue(QStringLiteral("plain"))), QString("plain"));

    // Content parts: text parts are joined, image parts are skipped.
    QJsonArray parts;
    QJsonObject textPart1;
    textPart1["type"] = QStringLiteral("text");
    textPart1["text"] = QStringLiteral("line1");
    parts.append(textPart1);
    QJsonObject imagePart;
    imagePart["type"] = QStringLiteral("image_url");
    imagePart["image_url"] = QJsonObject{{"url", QStringLiteral("data:image/png;base64,AAA=")}};
    parts.append(imagePart);
    QJsonObject textPart2;
    textPart2["type"] = QStringLiteral("text");
    textPart2["text"] = QStringLiteral("line2");
    parts.append(textPart2);
    QCOMPARE(toolResultText(QJsonValue(parts)), QString("line1\nline2"));

    // No content at all.
    QCOMPARE(toolResultText(QJsonValue()), QString());
}

// ============================================================================
// EditFileTool argument tolerance / result
// ============================================================================

void LlamaToolsTest::editfile_editsAsJsonString()
{
    writeTextFile(gTempDir->path() + "/str.txt", QStringLiteral("alpha\n"));
    QJsonObject args;
    args[QStringLiteral("path")] = QStringLiteral("str.txt");
    args[QStringLiteral("edits")]
        = QStringLiteral("[{\"oldText\": \"alpha\", \"newText\": \"beta\"}]");
    auto [output, ok] = runTool<Tools::EditFileTool>(args);
    QVERIFY2(ok, qPrintable(output));
    QCOMPARE(readTextFile(gTempDir->path() + "/str.txt"), QString("beta\n"));
}

void LlamaToolsTest::editfile_editsAsObject()
{
    writeTextFile(gTempDir->path() + "/obj.txt", QStringLiteral("alpha\n"));
    QJsonObject edit;
    edit[QStringLiteral("oldText")] = QStringLiteral("alpha");
    edit[QStringLiteral("newText")] = QStringLiteral("beta");
    QJsonObject args;
    args[QStringLiteral("path")] = QStringLiteral("obj.txt");
    args[QStringLiteral("edits")] = edit; // single object, not an array
    auto [output, ok] = runTool<Tools::EditFileTool>(args);
    QVERIFY2(ok, qPrintable(output));
    QCOMPARE(readTextFile(gTempDir->path() + "/obj.txt"), QString("beta\n"));
}

void LlamaToolsTest::editfile_legacyTopLevel()
{
    writeTextFile(gTempDir->path() + "/legacy.txt", QStringLiteral("alpha\n"));
    QJsonObject args;
    args[QStringLiteral("path")] = QStringLiteral("legacy.txt");
    args[QStringLiteral("oldText")] = QStringLiteral("alpha");
    args[QStringLiteral("newText")] = QStringLiteral("beta");
    auto [output, ok] = runTool<Tools::EditFileTool>(args);
    QVERIFY2(ok, qPrintable(output));
    QCOMPARE(readTextFile(gTempDir->path() + "/legacy.txt"), QString("beta\n"));
}

void LlamaToolsTest::editfile_resultContainsDiff()
{
    writeTextFile(gTempDir->path() + "/diff.txt", QStringLiteral("alpha\nbeta\ngamma\n"));
    QJsonObject edit;
    edit[QStringLiteral("oldText")] = QStringLiteral("beta");
    edit[QStringLiteral("newText")] = QStringLiteral("BETA");
    QJsonObject args;
    args[QStringLiteral("path")] = QStringLiteral("diff.txt");
    args[QStringLiteral("edits")] = QJsonArray{edit};
    auto [output, ok] = runTool<Tools::EditFileTool>(args);
    QVERIFY2(ok, qPrintable(output));
    // The model sees the change without re-reading the file: a real unified
    // diff with context lines and an @@ header showing where it landed.
    QVERIFY(output.contains(QStringLiteral("```diff")));
    QVERIFY(output.contains(QStringLiteral("@@ -1,3 +1,3 @@")));
    QVERIFY(output.contains(QStringLiteral(" alpha")));
    QVERIFY(output.contains(QStringLiteral("-beta")));
    QVERIFY(output.contains(QStringLiteral("+BETA")));
    QVERIFY(output.contains(QStringLiteral(" gamma")));
}

void LlamaToolsTest::editfile_crlfEditTexts()
{
    // A model that copied CRLF text still matches exactly, and the
    // replacement cannot come out as "\r\r\n".
    writeTextFile(gTempDir->path() + "/crlf.txt", QStringLiteral("a\r\nb\r\nc\r\n"));
    QJsonObject edit;
    edit[QStringLiteral("oldText")] = QStringLiteral("b\r\nc");
    edit[QStringLiteral("newText")] = QStringLiteral("B\r\nC");
    QJsonObject args;
    args[QStringLiteral("path")] = QStringLiteral("crlf.txt");
    args[QStringLiteral("edits")] = QJsonArray{edit};
    auto [output, ok] = runTool<Tools::EditFileTool>(args);
    QVERIFY2(ok, qPrintable(output));
    QCOMPARE(readTextFile(gTempDir->path() + "/crlf.txt"),
             QString(QStringLiteral("a\r\nB\r\nC\r\n")));
    QVERIFY(!readTextFile(gTempDir->path() + "/crlf.txt").contains(QStringLiteral("\r\r\n")));
}

void LlamaToolsTest::editfile_sourceLocations()
{
    // A successful edit points at the changed line of the edited file; a failed
    // one (or a missing path) points nowhere.
    writeTextFile(gTempDir->path() + "/src.txt", QStringLiteral("alpha\nbeta\ngamma\n"));
    QJsonObject edit;
    edit[QStringLiteral("oldText")] = QStringLiteral("beta");
    edit[QStringLiteral("newText")] = QStringLiteral("BETA");
    QJsonObject args;
    args[QStringLiteral("path")] = QStringLiteral("src.txt");
    args[QStringLiteral("edits")] = QJsonArray{edit};
    auto [output, ok] = runTool<Tools::EditFileTool>(args);
    QVERIFY2(ok, qPrintable(output));

    Tools::EditFileTool tool;
    const QVector<SourceLocation> locs = tool.sourceLocations(args, output, ok);
    QCOMPARE(locs.size(), 1);
    QCOMPARE(locs.first().line, 2);
    QCOMPARE(locs.first().file, Utils::FilePath::fromString(gTempDir->path() + "/src.txt"));

    // Failure and missing path give no locations.
    QVERIFY(tool.sourceLocations(args, QStringLiteral("error"), false).isEmpty());
    QVERIFY(tool.sourceLocations(QJsonObject{}, output, true).isEmpty());
}

void LlamaToolsTest::applypatch_updateResultContainsDiff()
{
    // The hunks were located by a fuzzy match, so the result carries the
    // diff of each updated file (added/deleted files get none).
    writeTextFile(gTempDir->filePath("patched.txt"), "line1\nline2\nline3\n");
    writeTextFile(gTempDir->filePath("gone.txt"), "bye\n");
    QJsonObject args;
    args[QStringLiteral("patchText")] = QStringLiteral(
        "*** Begin Patch\n"
        "*** Update File: patched.txt\n"
        "@@\n"
        " line1\n"
        "-line2\n"
        "+LINE2\n"
        " line3\n"
        "*** Add File: fresh.txt\n"
        "+new content\n"
        "*** Delete File: gone.txt\n"
        "*** End Patch");
    auto [output, ok] = runTool<LlamaCpp::ApplyPatchTool>(args);
    QVERIFY2(ok, qPrintable(output));
    QVERIFY(output.contains(QStringLiteral("M patched.txt")));
    QVERIFY(output.contains(QStringLiteral("A fresh.txt")));
    QVERIFY(output.contains(QStringLiteral("D gone.txt")));
    // Exactly one diff block: the updated file (the added file's content is
    // already known to the model, the deletion has none), labeled by name.
    QCOMPARE(output.count(QStringLiteral("```diff")), 1);
    QVERIFY(output.contains(QStringLiteral("Diff for patched.txt:")));
    QVERIFY(output.contains(QStringLiteral("-line2")));
    QVERIFY(output.contains(QStringLiteral("+LINE2")));
    QVERIFY(output.contains(QStringLiteral(" line1")));
    QVERIFY(output.contains(QStringLiteral(" line3")));
}

void LlamaToolsTest::applypatch_multiSectionUpdateDiff()
{
    // Several Update sections for the same file in one patch produce a single
    // diff of the whole change (original content -> final content).
    writeTextFile(gTempDir->filePath("multi.txt"), "a\nb\nc\nd\ne\n");
    QJsonObject args;
    args[QStringLiteral("patchText")] = QStringLiteral(
        "*** Begin Patch\n"
        "*** Update File: multi.txt\n"
        "@@\n"
        " a\n"
        "-b\n"
        "+B\n"
        " c\n"
        "*** Update File: multi.txt\n"
        "@@\n"
        " c\n"
        "-d\n"
        "+D\n"
        " e\n"
        "*** End Patch");
    auto [output, ok] = runTool<LlamaCpp::ApplyPatchTool>(args);
    QVERIFY2(ok, qPrintable(output));
    QCOMPARE(output.count(QStringLiteral("```diff")), 1);
    QVERIFY(output.contains(QStringLiteral("Diff for multi.txt:")));
    // Both sections' changes are in the one diff, against the original content.
    QVERIFY(output.contains(QStringLiteral("-b")));
    QVERIFY(output.contains(QStringLiteral("+B")));
    QVERIFY(output.contains(QStringLiteral("-d")));
    QVERIFY(output.contains(QStringLiteral("+D")));
    QCOMPARE(readTextFile(gTempDir->filePath("multi.txt")), QString("a\nB\nc\nD\ne\n"));
}

void LlamaToolsTest::applypatch_caseVariantPathsMergeDiff()
{
    // Case-variant paths name the same file only on case-insensitive filesystems.
    writeTextFile(gTempDir->filePath("CaseProbe.txt"), "x\n");
    const bool caseInsensitive = QFile::exists(gTempDir->filePath("caseprobe.txt"));
    QFile::remove(gTempDir->filePath("CaseProbe.txt"));
    if (!caseInsensitive)
        QSKIP("The filesystem is case-sensitive; case-variant paths are distinct files.");

    // Paths differing only in case name the same file, so the sections
    // accumulate into one change and get a single diff.
    writeTextFile(gTempDir->filePath("case.txt"), "a\nb\n");
    QJsonObject args;
    args[QStringLiteral("patchText")] = QStringLiteral(
        "*** Begin Patch\n"
        "*** Update File: case.txt\n"
        "@@\n"
        "-a\n"
        "+A\n"
        "*** Update File: CASE.TXT\n"
        "@@\n"
        "-b\n"
        "+B\n"
        "*** End Patch");
    auto [output, ok] = runTool<LlamaCpp::ApplyPatchTool>(args);
    QVERIFY2(ok, qPrintable(output));
    QCOMPARE(output.count(QStringLiteral("```diff")), 1);
    QVERIFY(output.contains(QStringLiteral("-a")));
    QVERIFY(output.contains(QStringLiteral("+A")));
    QVERIFY(output.contains(QStringLiteral("-b")));
    QVERIFY(output.contains(QStringLiteral("+B")));
    QCOMPARE(readTextFile(gTempDir->filePath("case.txt")), QString("A\nB\n"));
}

void LlamaToolsTest::applypatch_sourceLocations()
{
    // An update points at the changed line, an add at the first line of the
    // created file, a move at the changed line of the new path; a delete points
    // nowhere. A failed patch points nowhere.
    writeTextFile(gTempDir->filePath("upd.txt"), "line1\nline2\nline3\n");
    writeTextFile(gTempDir->filePath("gone.txt"), "bye\n");
    writeTextFile(gTempDir->filePath("mov.txt"), "one\ntwo\nthree\n");
    QJsonObject args;
    args[QStringLiteral("patchText")] = QStringLiteral(
        "*** Begin Patch\n"
        "*** Update File: upd.txt\n"
        "@@\n"
        " line1\n"
        "-line2\n"
        "+LINE2\n"
        " line3\n"
        "*** Add File: fresh.txt\n"
        "+new content\n"
        "*** Delete File: gone.txt\n"
        "*** Update File: mov.txt\n"
        "*** Move to: moved.txt\n"
        "@@\n"
        " one\n"
        "-two\n"
        "+TWO\n"
        " three\n"
        "*** End Patch");
    auto [output, ok] = runTool<LlamaCpp::ApplyPatchTool>(args);
    QVERIFY2(ok, qPrintable(output));

    LlamaCpp::ApplyPatchTool tool;
    const QVector<SourceLocation> locs = tool.sourceLocations(args, output, ok);
    QCOMPARE(locs.size(), 3);
    // The update: line 2 of upd.txt (the added LINE2).
    QCOMPARE(locs.first().line, 2);
    QCOMPARE(locs.first().file, Utils::FilePath::fromString(gTempDir->filePath("upd.txt")));
    // The add: line 1 of fresh.txt.
    QCOMPARE(locs.at(1).line, 1);
    QCOMPARE(locs.at(1).file, Utils::FilePath::fromString(gTempDir->filePath("fresh.txt")));
    // The move: the changed line is located in the file at its *new* path.
    QCOMPARE(locs.last().line, 2);
    QCOMPARE(locs.last().file, Utils::FilePath::fromString(gTempDir->filePath("moved.txt")));

    // A failed patch gives no locations.
    QVERIFY(tool.sourceLocations(args, QStringLiteral("error"), false).isEmpty());
}

void LlamaToolsTest::patch_firstChangedLines()
{
    // One entry per hunk, at the first added line; a pure deletion falls back to
    // the hunk start; surrounding text (a tool result) is ignored.
    const QString diff = QStringLiteral(
        "Successfully replaced 1 block(s) in a.txt.\n"
        "```diff\n"
        "@@ -1,3 +1,3 @@\n"
        " alpha\n"
        "-beta\n"
        "+BETA\n"
        " gamma\n"
        "@@ -10,1 +10,1 @@\n"
        "-x\n"
        "+X\n"
        "```\n");
    QCOMPARE(Patch::firstChangedLines(diff), QVector<int>({2, 10}));

    // A pure deletion hunk has no added line: the hunk start (clamped to 1).
    QCOMPARE(Patch::firstChangedLines(QStringLiteral("@@ -3,1 +2,0 @@\n-gone\n")),
             QVector<int>({2}));

    // Headers without counts (git omits them for 1) and odd spacing are
    // accepted, like by the patch parser.
    QCOMPARE(Patch::firstChangedLines(QStringLiteral("@@ -5 +5 @@\n-a\n+B\n")),
             QVector<int>({5}));

    // A blank context line (the space prefix omitted) still counts as a
    // context line, so a later addition is located correctly.
    QCOMPARE(Patch::firstChangedLines(QStringLiteral("@@ -1,4 +1,4 @@\n alpha\n\n-beta\n+BETA\n")),
             QVector<int>({3}));

    // No hunk at all.
    QVERIFY(Patch::firstChangedLines(QStringLiteral("just some text")).isEmpty());
}

// ============================================================================
// repairJson (string-literal repair for small-model tool arguments)
// ============================================================================

void LlamaToolsTest::repairJson_controlChars()
{
    // A real newline and tab inside a JSON string (the #1 small-model
    // malformations, e.g. multi-line bash commands).  Qt's parser already
    // tolerates these; the repair must keep the value intact.
    const QString broken = QStringLiteral("{\"command\": \"echo hi\n\tworld\"}");
    const QString repaired = repairJson(broken);
    QVERIFY(repaired != broken);
    QJsonParseError err;
    const QJsonDocument doc = QJsonDocument::fromJson(repaired.toUtf8(), &err);
    QVERIFY2(err.error == QJsonParseError::NoError, qPrintable(repaired));
    QCOMPARE(doc.object().value(QStringLiteral("command")).toString(),
             QString(QStringLiteral("echo hi\n\tworld")));
}

void LlamaToolsTest::repairJson_invalidEscapes()
{
    // A backslash before an invalid escape character (a Windows-ish path): Qt's parser accepts it
    // but silently drops the backslash ("C:.projects"); the repair doubles it, so the tool receives the intended literal.
    const QString broken = QStringLiteral("{\"path\": \"C:\\.projects\"}");
    QJsonParseError err;
    const QJsonDocument unrepaired = QJsonDocument::fromJson(broken.toUtf8(), &err);
    QCOMPARE(unrepaired.object().value(QStringLiteral("path")).toString(),
             QString(QStringLiteral("C:.projects")));

    const QJsonDocument doc = QJsonDocument::fromJson(repairJson(broken).toUtf8(), &err);
    QVERIFY2(err.error == QJsonParseError::NoError, qPrintable(repairJson(broken)));
    QCOMPARE(doc.object().value(QStringLiteral("path")).toString(),
             QString(QStringLiteral("C:\\.projects")));
}

void LlamaToolsTest::repairJson_validUnchanged()
{
    const QString valid = QStringLiteral("{\"a\": 1, \"b\": \"x\\n\\u0041\\t\", \"c\": true}");
    QCOMPARE(repairJson(valid), valid);
}

void LlamaToolsTest::repairJson_structureNotFixed()
{
    // Truncated / structurally broken JSON is out of scope: the repair must
    // not hide it (the caller reports the parse failure to the model).
    QJsonParseError err;
    const QString truncated = QStringLiteral("{\"a\": \"b\"");
    QVERIFY(QJsonDocument::fromJson(repairJson(truncated).toUtf8(), &err).isNull());

    const QString notJson = QStringLiteral("sure, here is the JSON: {\"a\": 1");
    QVERIFY(QJsonDocument::fromJson(repairJson(notJson).toUtf8(), &err).isNull());
}

// ============================================================================
// Repeated-call loop detection (toolCallSignature + ToolCallLoopDetector)
// ============================================================================

void LlamaToolsTest::toolCallSignature_normalization()
{
    // Whitespace and key-order differences must not hide a repeat.
    const QString a = toolCallSignature(QStringLiteral("bash"),
                                        QStringLiteral("{\"command\": \"ls -la\", \"workdir\": \"/tmp\"}"));
    const QString b = toolCallSignature(QStringLiteral("bash"),
                                        QStringLiteral("  { \"workdir\":\"/tmp\", \"command\":\"ls -la\" }  "));
    QCOMPARE(a, b);

    // Different arguments (or a different tool) produce different signatures.
    const QString c = toolCallSignature(QStringLiteral("bash"),
                                        QStringLiteral("{\"command\": \"ls -la\", \"workdir\": \"/var\"}"));
    QVERIFY(a != c);
    QVERIFY(a != toolCallSignature(QStringLiteral("read_file"),
                                   QStringLiteral("{\"command\": \"ls -la\", \"workdir\": \"/tmp\"}")));
}

void LlamaToolsTest::toolCallSignature_malformedFallback()
{
    // Structurally broken JSON is not repaired; the signature falls back to
    // the trimmed raw arguments (leading/trailing whitespace still normalized).
    const QString broken = QStringLiteral("{\"command\": \"ls\"");
    QCOMPARE(toolCallSignature(QStringLiteral("bash"), broken),
             toolCallSignature(QStringLiteral("bash"), QStringLiteral("  ") + broken + QStringLiteral("\n\t")));
    QVERIFY(toolCallSignature(QStringLiteral("bash"), broken)
            != toolCallSignature(QStringLiteral("bash"), QStringLiteral("{\"command\": \"ls\"}")));
}

void LlamaToolsTest::toolCallLoopDetector_occurrenceCounts()
{
    ToolCallLoopDetector detector; // window 12, limit 3
    QCOMPARE(detector.record(QStringLiteral("a")), 1);
    QCOMPARE(detector.record(QStringLiteral("b")), 1);
    QCOMPARE(detector.record(QStringLiteral("a")), 2);
    QCOMPARE(detector.record(QStringLiteral("a")), 3); // >= repeatLimit(): stuck
    // The flagged call is still recorded, so further repeats keep reporting.
    QCOMPARE(detector.record(QStringLiteral("a")), 4);
    QCOMPARE(detector.repeatLimit(), ToolCallLoopDetector::kDefaultRepeatLimit);
}

void LlamaToolsTest::toolCallLoopDetector_windowEviction()
{
    // The window keeps only the most recent calls; an evicted signature
    // starts counting from scratch.
    ToolCallLoopDetector detector(3, 3);
    QCOMPARE(detector.record(QStringLiteral("a")), 1);
    detector.record(QStringLiteral("x"));
    detector.record(QStringLiteral("y"));
    detector.record(QStringLiteral("z")); // "a" evicted
    QCOMPARE(detector.record(QStringLiteral("a")), 1);
}

void LlamaToolsTest::callSimilarity_nearDuplicatesAndDistinct()
{
    // Identical signatures are fully similar.
    const QString a = toolCallSignature(QStringLiteral("bash"),
                                        QStringLiteral("{\"command\": \"ls -la\"}"));
    QCOMPARE(callSimilarity(a, a), 1.0);

    // Only the digits differ (the tt474/tt475 case): identical after digit collapse.
    const QString filler = QStringLiteral("alpha beta gamma delta epsilon zeta eta theta iota kappa");
    const QString a474 = toolCallSignature(QStringLiteral("bash"),
        QStringLiteral("{\"command\": \"cat > /tmp/tt474.cc <<EOF %1 EOF; "
                       "safec++ -fsyntax-only -std=c++20 /tmp/tt474.cc 2>&1 | head -6\"}")
            .arg(filler));
    const QString a475 = toolCallSignature(QStringLiteral("bash"),
        QStringLiteral("{\"command\": \"cat > /tmp/tt475.cc <<EOF %1 EOF; "
                       "safec++ -fsyntax-only -std=c++20 /tmp/tt475.cc 2>&1 | head -6\"}")
            .arg(filler));
    QVERIFY(callSimilarity(a474, a475) >= ToolCallLoopDetector::kClusterSimilarity);

    // A one-token difference in a long command stays above the threshold...
    const QString a476 = toolCallSignature(QStringLiteral("bash"),
        QStringLiteral("{\"command\": \"cat > /tmp/tt476.cc <<EOF %1 lambda EOF; "
                       "safec++ -fsyntax-only -std=c++20 /tmp/tt476.cc 2>&1 | head -6\"}")
            .arg(filler));
    QVERIFY(callSimilarity(a474, a476) >= ToolCallLoopDetector::kClusterSimilarity);

    // ...while genuinely different calls fall below it (measured: ~0.71, ~0.85).
    const QString readA = toolCallSignature(QStringLiteral("read_file"),
                                            QStringLiteral("{\"file_path\": \"src/a.cpp\"}"));
    const QString readB = toolCallSignature(QStringLiteral("read_file"),
                                            QStringLiteral("{\"file_path\": \"src/b.cpp\"}"));
    QVERIFY(callSimilarity(readA, readB) < ToolCallLoopDetector::kClusterSimilarity);

    const QString editX = toolCallSignature(QStringLiteral("edit_file"),
        QStringLiteral("{\"path\": \"src/foo.cpp\", \"edits\": [{\"oldText\": "
                       "\"int x = 1;\", \"newText\": \"int x = 2;\"}]}"));
    const QString editY = toolCallSignature(QStringLiteral("edit_file"),
        QStringLiteral("{\"path\": \"src/foo.cpp\", \"edits\": [{\"oldText\": "
                       "\"int y = 1;\", \"newText\": \"int y = 2;\"}]}"));
    QVERIFY(callSimilarity(editX, editY) < ToolCallLoopDetector::kClusterSimilarity);

    // Empty token sets are fully similar (nothing to distinguish).
    QCOMPARE(callSimilarity(QString(), QString()), 1.0);

    // Letters of any script are kept whole: an accented letter does not split its token
    // (it used to, so "café"/"cafe"-style pairs could be mistaken for duplicates).
    QVERIFY(callSimilarityTokens(QStringLiteral("ls caf\u00e9.txt")).contains(QStringLiteral("caf\u00e9")));
    const QString accentA = toolCallSignature(QStringLiteral("bash"),
                                              QStringLiteral("{\"command\": \"cat caf\u00e9.txt\"}"));
    const QString accentB = toolCallSignature(QStringLiteral("bash"),
                                              QStringLiteral("{\"command\": \"cat cafe.txt\"}"));
    QVERIFY(callSimilarity(accentA, accentB) < ToolCallLoopDetector::kClusterSimilarity);
}

void LlamaToolsTest::toolCallLoopDetector_clusterSize()
{
    ToolCallLoopDetector detector; // window 12, limit 3, fuzzy limit 5
    QCOMPARE(detector.fuzzyRepeatLimit(), ToolCallLoopDetector::kDefaultFuzzyRepeatLimit);

    // Near-duplicate variants (digits differ) grow one cluster.
    for (int i = 474; i <= 478; ++i) {
        const QString sig = toolCallSignature(
            QStringLiteral("bash"),
            QStringLiteral("{\"command\": \"cat > /tmp/tt%1.cc <<EOF ... EOF; "
                           "safec++ -fsyntax-only /tmp/tt%1.cc\"}").arg(i));
        detector.record(sig);
        QCOMPARE(detector.clusterSize(sig), i - 474 + 1);
    }

    // A distinct call starts its own cluster of one.
    const QString other = toolCallSignature(QStringLiteral("read_file"),
                                            QStringLiteral("{\"file_path\": \"src/main.cpp\"}"));
    detector.record(other);
    QCOMPARE(detector.clusterSize(other), 1);

    // Exact repeats count towards the cluster too.
    const QString dup = toolCallSignature(QStringLiteral("bash"),
        QStringLiteral("{\"command\": \"cat > /tmp/tt474.cc <<EOF ... EOF; "
                       "safec++ -fsyntax-only /tmp/tt474.cc\"}"));
    detector.record(dup);
    QCOMPARE(detector.clusterSize(dup), 6);

    // recentCalls() exposes the window, oldest first.
    QCOMPARE(detector.recentCalls().size(), 7);

    // Eviction shrinks the cluster.
    ToolCallLoopDetector small(3, 3, 2);
    for (int i = 1; i <= 3; ++i) {
        const QString sig = toolCallSignature(QStringLiteral("bash"),
                                              QStringLiteral("{\"command\": \"cmd %1\"}").arg(i));
        small.record(sig);
    }
    QCOMPARE(small.clusterSize(toolCallSignature(QStringLiteral("bash"),
                                                 QStringLiteral("{\"command\": \"cmd 3\"}"))),
             3);
    small.record(QStringLiteral("unrelated call about something entirely different"));
    QCOMPARE(small.clusterSize(toolCallSignature(QStringLiteral("bash"),
                                                 QStringLiteral("{\"command\": \"cmd 3\"}"))),
             2);
}

// ============================================================================
// Memory search (FTS5 index over past conversations)
// ============================================================================

void LlamaToolsTest::memoryIndex_chunkContent()
{
    QCOMPARE(MemoryIndex::chunkContent({}).size(), 0);
    QCOMPARE(MemoryIndex::chunkContent(QStringLiteral("   \n  ")), QStringList());

    // A short message is a single chunk.
    QCOMPARE(MemoryIndex::chunkContent(QStringLiteral("hello\nworld")),
             QStringList({QStringLiteral("hello\nworld")}));

    // Long content is split into bounded chunks, none losing a line.
    QStringList lines;
    for (int i = 0; i < 200; ++i)
        lines << QStringLiteral("line %1 is a plain filler line").arg(i);
    const QStringList chunks = MemoryIndex::chunkContent(lines.join('\n'));
    QVERIFY(chunks.size() > 1);
    for (const QString &chunk : chunks) {
        QVERIFY2(chunk.size() <= 1500, qPrintable(chunk));
        QVERIFY(chunk.contains(QStringLiteral("filler")));
    }
    // The tail of the message ends the last chunk.
    QVERIFY(chunks.last().endsWith(QStringLiteral("line 199 is a plain filler line")));

    // A single line longer than the cap is hard-split, so every chunk stays
    // bounded.
    const QStringList longLine =
            MemoryIndex::chunkContent(QString(5000, QLatin1Char('x')));
    QVERIFY(longLine.size() > 1);
    for (const QString &chunk : longLine)
        QVERIFY2(chunk.size() <= 1500, qPrintable(QString::number(chunk.size())));
}

void LlamaToolsTest::memoryIndex_matchExpression()
{
    // Plain words become quoted, OR-ed tokens.
    QCOMPARE(MemoryIndex::matchExpression(QStringLiteral("staging port 8081")),
             QStringLiteral("\"staging\" OR \"port\" OR \"8081\""));

    // FTS5 operators in the query are neutralized by the quoting.
    QCOMPARE(MemoryIndex::matchExpression(QStringLiteral("don't \"do\" that AND stuff*")),
             QStringLiteral("\"don\" OR \"do\" OR \"that\" OR \"AND\" OR \"stuff\""));

    // Single-character tokens are dropped.
    QCOMPARE(MemoryIndex::matchExpression(QStringLiteral("a b c")), QString());

    // Identifier-looking tokens are split on their camelCase boundaries.
    QCOMPARE(MemoryIndex::matchExpression(QStringLiteral("getUser data")),
             QStringLiteral("\"getUser\" OR \"get\" OR \"User\" OR \"data\""));

    // The token list is capped.
    QStringList many;
    for (int i = 0; i < 20; ++i)
        many << QStringLiteral("word%1").arg(i);
    QCOMPARE(MemoryIndex::matchExpression(many.join(' ')).count(QStringLiteral(" OR ")), 11);
}

void LlamaToolsTest::memoryIndex_search()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    // db and index live in a scope so the connection object is gone before
    // removeDatabase() (removing it while the object is alive warns).
    {
        QSqlDatabase db = QSqlDatabase::addDatabase("QSQLITE", QStringLiteral("memoryIndexTest"));
        db.setDatabaseName(dir.path() + QStringLiteral("/mem.db"));
        QVERIFY(db.open());
        {
            QSqlQuery q(db);
            q.exec("CREATE TABLE conversations (id TEXT PRIMARY KEY, lastModified INTEGER, "
                   "currNode INTEGER, name TEXT, parent TEXT, workdir TEXT)");
            q.exec("CREATE TABLE messages (id INTEGER PRIMARY KEY AUTOINCREMENT, convId TEXT, "
                   "type TEXT, timestamp INTEGER, role TEXT, content TEXT, timings TEXT, extra TEXT, "
                   "parent INTEGER, children TEXT)");
            q.exec("INSERT INTO conversations (id, lastModified, currNode, name, parent, workdir) "
                   "VALUES ('conv-a', 0, 0, 'Server ports', '', '/proj/a')");
            q.exec("INSERT INTO conversations (id, lastModified, currNode, name, parent, workdir) "
                   "VALUES ('conv-b', 0, 0, 'Smoothies', '', '/proj/b')");
        }

        MemoryIndex index(db);
        index.init();
        if (!index.isAvailable())
            QSKIP("This Qt build's SQLite has no FTS5");

        const qint64 now = QDateTime::currentMSecsSinceEpoch();
        index.indexMessage(1, "conv-a", "user", now,
                           "The staging llama-server runs on port 8081 because 8080 is taken.");
        index.indexMessage(2, "conv-a", "assistant", now,
                           "Got it. I noted the staging server uses port 8081.");
        index.indexMessage(3, "conv-b", "user", now, "Banana smoothie recipe with oat milk.");
        // Tool results are not part of the searchable memory.
        index.indexMessage(4, "conv-b", "tool", now, "top secret tool output");

        const QVector<MemoryHit> stagingHits = index.search("staging port", 5, "/proj/a");
        QCOMPARE(stagingHits.size(), 2);
        for (const MemoryHit &hit : stagingHits) {
            QCOMPARE(hit.convId, QString("conv-a"));
            QCOMPARE(hit.convName, QString("Server ports"));
            QVERIFY(hit.content.contains(QStringLiteral("staging")));
        }

        // The search is scoped to the workdir the conversations happened in.
        QCOMPARE(index.search("staging port", 5, "/proj/b").size(), 0);
        QCOMPARE(index.search("staging port", 5, "/proj/none").size(), 0);

        const QVector<MemoryHit> bananaHits = index.search("banana", 5, "/proj/b");
        QCOMPARE(bananaHits.size(), 1);
        QCOMPARE(bananaHits.first().convId, QString("conv-b"));
        // The hit carries the full chunk body, not a snippet window.
        QCOMPARE(bananaHits.first().content,
                 QStringLiteral("Banana smoothie recipe with oat milk."));

        // The running conversation is excluded from the results.
        QCOMPARE(index.search("banana", 5, "/proj/b", "conv-b").size(), 0);
        QCOMPARE(index.search("banana", 5, "/proj/b", "conv-a").size(), 1);

        // Only the visible reply is indexed: the thinking lives in its own field
        // (Message::reasoning) and never reaches the index.
        index.indexMessage(10, "conv-b", "assistant", now,
                           QStringLiteral("The mango deal is settled at 3 euros."));
        QCOMPARE(index.search("market", 5, "/proj/b").size(), 0);
        const QVector<MemoryHit> mangoHits = index.search("mango settled", 5, "/proj/b");
        QCOMPARE(mangoHits.size(), 1);
        QVERIFY(mangoHits.first().content.contains(QStringLiteral("3 euros")));

        QCOMPARE(index.search("top secret tool", 5, "/proj/b").size(), 0);
        QCOMPARE(index.search("", 5, "/proj/a").size(), 0);

        // Stemming: porter reduces "searching"/"errors" to the query's forms.
        index.indexMessage(7, "conv-a", "user", now, "We were searching for errors in the build log");
        QVERIFY(index.search("search error", 5, "/proj/a").size() >= 1);

        // camelCase: the query's identifier hits the index's split tokens column.
        index.indexMessage(6, "conv-b", "user", now, "the getUserData function caches results");
        const QVector<MemoryHit> camelHits = index.search("getUser", 5, "/proj/b");
        QVERIFY(camelHits.size() >= 1);
        QVERIFY(camelHits.first().content.contains(QStringLiteral("getUserData")));

        // Re-indexing replaces the old chunks (idempotent).
        index.indexMessage(1, "conv-a", "user", now, "The port was changed to 9090.");
        QCOMPARE(index.search("staging", 5, "/proj/a").size(), 1); // only the assistant message left
        QCOMPARE(index.search("9090", 5, "/proj/a").size(), 1);

        // Removal.
        index.removeMessage(2);
        QCOMPARE(index.search("staging", 5, "/proj/a").size(), 0);

        // Special characters in the query must not break the MATCH expression.
        index.indexMessage(5, "conv-a", "user", now, "Do not ship that build");
        QVERIFY(index.search("don't \"do\" that AND build*", 5, "/proj/a").size() >= 1);

        // At most one hit per message: the chunks of a long message do not
        // fill the result list.
        QString many;
        for (int i = 0; i < 120; ++i)
            many += QStringLiteral("release step %1 of the rollout\n").arg(i);
        index.indexMessage(8, "conv-a", "user", now, many);
        index.indexMessage(9, "conv-a", "user", now, "the release is ready");
        const QVector<MemoryHit> releaseHits = index.search("release", 5, "/proj/a");
        QCOMPARE(releaseHits.size(), 2);
        QSet<qint64> releaseIds;
        for (const MemoryHit &hit : releaseHits) {
            QVERIFY(!releaseIds.contains(hit.msgId));
            releaseIds.insert(hit.msgId);
        }

        // rebuild() repopulates the index from the messages table.
        {
            QSqlQuery q(db);
            q.exec("INSERT INTO messages (convId, type, timestamp, role, content) "
                   "VALUES ('conv-b', 'text', 0, 'user', 'Rebuilt from the table: kiwi fruit')");
            q.exec("DELETE FROM message_chunks");
        }
        index.rebuild();
        const QVector<MemoryHit> kiwiHits = index.search("kiwi", 5, "/proj/b");
        QCOMPARE(kiwiHits.size(), 1);
        QCOMPARE(kiwiHits.first().convId, QString("conv-b"));

        db.close();
    }
    QSqlDatabase::removeDatabase(QStringLiteral("memoryIndexTest"));
}

void LlamaToolsTest::memorySearchTool_endToEnd()
{
    // Point the Storage singleton at a scratch database; it must not have
    // been created earlier in this process.  The singleton keeps the
    // database open for the rest of the process, so the temporary directory
    // must outlive this test: it is leaked on purpose.
    static QTemporaryDir *dir = new QTemporaryDir;
    QVERIFY(dir->isValid());
    // Restores the environment when the scope is left, even on an early
    // assertion failure.
    struct EnvGuard {
        ~EnvGuard() { qunsetenv("LLAMA_CPP_TEST_DB"); }
    } envGuard;
    Q_UNUSED(envGuard);
    qputenv("LLAMA_CPP_TEST_DB", (dir->path() + QStringLiteral("/mem.db")).toUtf8());
    Storage &storage = Storage::instance();
    if (!storage.memoryIndexAvailable())
        QSKIP("This Qt build's SQLite has no FTS5");

    const Conversation c1 = storage.createConversation("Server ports", {},
                                                       toolsWorkingDirectory().toFSPathString());
    Message m1;
    m1.convId = c1.id;
    m1.type = "text";
    m1.timestamp = QDateTime::currentMSecsSinceEpoch();
    m1.role = "user";
    m1.content = "The staging llama-server runs on port 8081 because 8080 is taken.";
    storage.appendMsg(m1, c1.currNode);

    // A conversation from a different working directory stays out of the
    // search scope.
    const Conversation c3 = storage.createConversation("Staging elsewhere", {},
                                                       QStringLiteral("/some/other/dir"));
    Message m3;
    m3.convId = c3.id;
    m3.type = "text";
    m3.timestamp = QDateTime::currentMSecsSinceEpoch();
    m3.role = "user";
    m3.content = "The staging llama-server here listens on port 9999.";
    storage.appendMsg(m3, c3.currNode);

    const Conversation c2 = storage.createConversation("Smoothies", {},
                                                       toolsWorkingDirectory().toFSPathString());
    Message m2;
    m2.convId = c2.id;
    m2.type = "text";
    m2.timestamp = QDateTime::currentMSecsSinceEpoch();
    m2.role = "user";
    m2.content = "Banana smoothie recipe with oat milk.";
    storage.appendMsg(m2, c2.currNode);

    Tools::MemSearchTool tool;
    QString output;
    bool ok = false;
    tool.run(QJsonObject{{"query", "staging port"}},
             [&](const QString &out, bool okFlag) {
                 output = out;
                 ok = okFlag;
             });
    QVERIFY(ok);
    QVERIFY(output.contains(QStringLiteral("8081")));
    // The hit carries the full message content, not a snippet window.
    QVERIFY(output.contains(
        QStringLiteral("The staging llama-server runs on port 8081 because 8080 is taken.")));
    QVERIFY(output.contains(QStringLiteral("Server ports")));
    QVERIFY(!output.contains(QLatin1String("banana")));
    // The same topic in a different working directory is not in scope.
    QVERIFY(!output.contains(QStringLiteral("9999")));
    QVERIFY(!output.contains(QStringLiteral("Staging elsewhere")));

    // The running conversation is excluded from the search, even though its
    // messages are indexed as they are stored.
    Message m4;
    m4.convId = c2.id;
    m4.type = "text";
    m4.timestamp = QDateTime::currentMSecsSinceEpoch();
    m4.role = "user";
    m4.content = "The staging port was changed to 8082 in this conversation.";
    storage.appendMsg(m4, c2.currNode);

    tool.setConversationId(c2.id);
    tool.run(QJsonObject{{"query", QStringLiteral("staging port 8082")}},
             [&](const QString &out, bool okFlag) {
                 output = out;
                 ok = okFlag;
             });
    QVERIFY(ok);
    QVERIFY(!output.contains(QStringLiteral("The staging port was changed")));

    // Without the exclusion the same message is found.
    tool.setConversationId(c1.id);
    tool.run(QJsonObject{{"query", QStringLiteral("staging port 8082")}},
             [&](const QString &out, bool okFlag) {
                 output = out;
                 ok = okFlag;
             });
    QVERIFY(ok);
    QVERIFY(output.contains(QStringLiteral("The staging port was changed")));
    tool.setConversationId(QString());

    // An empty query fails with a message instead of crashing.
    tool.run(QJsonObject{{"query", ""}},
             [&](const QString &, bool okFlag) { ok = okFlag; });
    QVERIFY(!ok);

    // Deleting a conversation removes it from the memory.
    storage.deleteConversation(c1.id);
    tool.run(QJsonObject{{"query", "8081"}},
             [&](const QString &out, bool okFlag) {
                 output = out;
                 ok = okFlag;
             });
    QVERIFY(ok);
    QVERIFY(output.contains(QStringLiteral("No matches")));

    storage.deleteConversation(c2.id);
    storage.deleteConversation(c3.id);
}

void LlamaToolsTest::modelLogoPixmap_paintsRequestedColor()
{
    // The logo SVGs fill with "currentColor"; the helper must paint the mark
    // in the requested palette color (the default black was invisible on a
    // dark background).
    const QColor color(200, 30, 30);
    const QPixmap pm = modelLogoPixmap(QStringLiteral("qwen"), 28, color);
    QVERIFY(!pm.isNull());
    QCOMPARE(pm.size(), QSize(int(28 * pm.devicePixelRatio()),
                              int(28 * pm.devicePixelRatio())));
    const QImage img = pm.toImage().convertToFormat(QImage::Format_ARGB32);
    int painted = 0;
    int offColor = 0;
    for (int y = 0; y < img.height(); ++y) {
        for (int x = 0; x < img.width(); ++x) {
            const QRgb px = img.pixel(x, y);
            if (qAlpha(px) == 0)
                continue;
            ++painted;
            if (qAbs(qRed(px) - color.red()) > 32
                    || qAbs(qGreen(px) - color.green()) > 32
                    || qAbs(qBlue(px) - color.blue()) > 32)
                ++offColor;
        }
    }
    QVERIFY(painted > 100);
    QVERIFY2(offColor < painted / 10,
             qPrintable(QStringLiteral("%1 of %2 painted pixels are off-color")
                            .arg(offColor)
                            .arg(painted)));
}

void LlamaToolsTest::modelLogoPixmap_fallbackIsLlamaMark()
{
    // An unknown brand falls back to the llama mark, painted the same way.
    const QPixmap pm = modelLogoPixmap(QStringLiteral("acme-super-model"), 28, Qt::white);
    QVERIFY(!pm.isNull());
    QCOMPARE(pm.size(), QSize(int(28 * pm.devicePixelRatio()),
                              int(28 * pm.devicePixelRatio())));
}

} // namespace LlamaCpp

QTEST_MAIN(LlamaCpp::LlamaToolsTest)
#include "llamatools_test.moc"
