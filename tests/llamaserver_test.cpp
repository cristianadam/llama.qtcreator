// Tests of the managed-server helpers.

#include <QtTest>

#include "llamacatalog.h"
#include "hostmemory.h"
#include "llamaserver.h"
#include "llamaruntime.h"
#include "modelintegrity.h"

#include <QDir>
#include <QFile>
#include <QCryptographicHash>
#include <QHash>
#include <QProcessEnvironment>
#include <QTemporaryDir>
#include <QUrl>

#include <utils/environment.h>
#include <utils/filepath.h>
#include <utils/hostosinfo.h>

using namespace LlamaCpp;

static void touchFile(const QString &path)
{
    QFile file(path);
    if (!file.open(QFile::WriteOnly))
        qWarning() << "touchFile: could not create" << path;
}

// Saves and restores the variables the HF cache resolution looks at (the
// test machine may set some of them).
static const char *const kCacheEnvVars[] = {
    "LLAMA_CACHE",
    "HF_HUB_CACHE",
    "HUGGINGFACE_HUB_CACHE",
    "HF_HOME",
    "XDG_CACHE_HOME",
    "HOME"
};

class CacheEnvGuard
{
public:
    CacheEnvGuard()
    {
        for (const char *name : kCacheEnvVars) {
            const QByteArray value = qgetenv(name);
            if (!value.isEmpty())
                m_saved.insert(name, value);
            qunsetenv(name);
        }
    }
    ~CacheEnvGuard()
    {
        for (const char *name : kCacheEnvVars) {
            qunsetenv(name);
            const QByteArray value = m_saved.value(name);
            if (!value.isEmpty())
                qputenv(name, value.constData());
        }
    }

private:
    QHash<QString, QByteArray> m_saved;
};

class LlamaServerTest : public QObject
{
    Q_OBJECT

private slots:
    void tokenize_simple();
    void tokenize_quotes();
    void tokenize_empty();
    void tokenize_whitespace();
    void tokenize_emptyQuotes();

    void serveArgs_llamaCli();
    void serveArgs_llamaServer();
    void serveArgs_noModelsDir();
    void serveArgs_extraArguments();

    void versionTag_buildNumber();
    void versionTag_bTag();
    void versionTag_none();

    void environment_colorForcing();
    void environment_apiKey();
    void environment_hfToken();

    void hostMemory_budget();
    void hostMemory_fitTiers();
    void hostMemory_listDevicesParsing();
    void hostMemory_deviceBudget();
    void hostMemory_probeFakeBinary();

    void connectAddress_wildcards();
    void connectAddress_unchanged();

    void installScript_ok();
    void installScript_httpError();
    void installScript_redirected();
    void installScript_wrongUri();
    void installScript_tooLarge();

    void managedDirectory_installScriptLocation();

    void quant_standard();
    void quant_udPrefix();
    void quant_iqMxfpF16();
    void quant_noQuant();
    void quant_familyNamesAreNoQuant();

    void sameModelId_basic();

    void parseModels_full();
    void parseModels_skipsEmptyEntries();
    void parseModels_malformed();
    void parseModels_failedLoad();

    void scanDir_topLevelFiles();
    void scanDir_subdirectories();
    void scanDir_sidecarsSkipped();
    void scanDir_missingOrEmpty();

    void formatSize_gb();
    void formatSize_mb();
    void formatSize_unknown();

    void sse_singleEvent();
    void sse_multipleEvents();
    void sse_splitAcrossChunks();
    void sse_ignoresNonDataLines();
    void sse_malformedJson();

    void progressTotals_multipleUrls();
    void progressTotals_empty();

    void hfCacheDir_envResolution();
    void diskSpace_hugeRequirement();
    void diskSpace_zeroRequirement();

    void classify_gated();
    void classify_notFound();
    void classify_rateLimit();
    void classify_diskFull();
    void classify_network();
    void classify_plain();
    void classify_tokenizerNotAuth();

    void integrity_expectedSha256();
    void integrity_contentSizeOf();
    void integrity_localPathForUrl();
    void integrity_localPathFallbackWithoutRefs();
    void integrity_sha256OfFile();
    void integrity_quantFromPath();
    void integrity_parallelVerify();

    void catalog_full();
    void catalog_modalitiesFromFlags();
    void catalog_modalitiesExplicit();
    void catalog_goodFirstModel();
    void catalog_malformed();
    void catalog_serverModelId();
};

void LlamaServerTest::tokenize_simple()
{
    QCOMPARE(tokenizeServeArguments(QStringLiteral("--ctx-size 8192")),
             (QStringList{QStringLiteral("--ctx-size"), QStringLiteral("8192")}));
}

void LlamaServerTest::tokenize_quotes()
{
    QCOMPARE(tokenizeServeArguments(QStringLiteral("--stop \"foo bar\" --temp")),
             (QStringList{QStringLiteral("--stop"),
                          QStringLiteral("foo bar"),
                          QStringLiteral("--temp")}));
}

void LlamaServerTest::tokenize_empty()
{
    QCOMPARE(tokenizeServeArguments(QString()), QStringList());
    QCOMPARE(tokenizeServeArguments(QStringLiteral("   \n\t ")), QStringList());
}

void LlamaServerTest::tokenize_whitespace()
{
    QCOMPARE(tokenizeServeArguments(QStringLiteral("  --a\n\t--b  ")),
             (QStringList{QStringLiteral("--a"), QStringLiteral("--b")}));
}

void LlamaServerTest::tokenize_emptyQuotes()
{
    QCOMPARE(tokenizeServeArguments(QStringLiteral("--x \"\"")),
             (QStringList{QStringLiteral("--x"), QString()}));
}

void LlamaServerTest::serveArgs_llamaCli()
{
    const QStringList args = buildServeArguments(
        QStringLiteral("llama"),
        QStringLiteral("127.0.0.1"),
        9931,
        QStringLiteral("/home/user/.llama/models"),
        QStringLiteral("--ctx-size 4096"));
    QCOMPARE(args.at(0), QStringLiteral("serve"));
    QVERIFY(args.contains(QStringLiteral("--host"))
            && args.at(args.indexOf(QStringLiteral("--host")) + 1) == QStringLiteral("127.0.0.1"));
    QVERIFY(args.contains(QStringLiteral("--port"))
            && args.at(args.indexOf(QStringLiteral("--port")) + 1) == QStringLiteral("9931"));
    QVERIFY(args.contains(QStringLiteral("--jinja")));
    QVERIFY(args.contains(QStringLiteral("--models-dir"))
            && args.at(args.indexOf(QStringLiteral("--models-dir")) + 1)
               == QStringLiteral("/home/user/.llama/models"));
    // The extra arguments go last, so they win on repeated flags.
    QCOMPARE(args.last(), QStringLiteral("4096"));
    QCOMPARE(args.at(args.size() - 2), QStringLiteral("--ctx-size"));
}

void LlamaServerTest::serveArgs_llamaServer()
{
    const QStringList args
        = buildServeArguments(QStringLiteral("llama-server"),
                              QStringLiteral("0.0.0.0"),
                              8080,
                              QString(),
                              QString());
    // A standalone llama-server takes the flags directly, no subcommand.
    QCOMPARE(args.at(0), QStringLiteral("--host"));
    QVERIFY(!args.contains(QStringLiteral("serve")));
    QVERIFY(!args.contains(QStringLiteral("--models-dir")));
}

void LlamaServerTest::serveArgs_noModelsDir()
{
    const QStringList args
        = buildServeArguments(QStringLiteral("llama"),
                              QStringLiteral("127.0.0.1"),
                              9931,
                              QString(),
                              QString());
    QVERIFY(!args.contains(QStringLiteral("--models-dir")));
}

void LlamaServerTest::serveArgs_extraArguments()
{
    const QStringList args
        = buildServeArguments(QStringLiteral("llama"),
                              QStringLiteral("127.0.0.1"),
                              9931,
                              QStringLiteral("/models"),
                              QStringLiteral("--cache-type-k q8_0 --stop \"end of text\""));
    QCOMPARE(args,
             (QStringList{QStringLiteral("serve"),
                          QStringLiteral("--host"),
                          QStringLiteral("127.0.0.1"),
                          QStringLiteral("--port"),
                          QStringLiteral("9931"),
                          QStringLiteral("--jinja"),
                          QStringLiteral("--models-dir"),
                          QStringLiteral("/models"),
                          QStringLiteral("--cache-type-k"),
                          QStringLiteral("q8_0"),
                          QStringLiteral("--stop"),
                          QStringLiteral("end of text")}));
}

void LlamaServerTest::versionTag_buildNumber()
{
    QCOMPARE(parseVersionTag(QStringLiteral(
                 "llama-server version 0.9.0 (build 12110, abcdef)")),
             QStringLiteral("b12110"));
}

void LlamaServerTest::versionTag_bTag()
{
    QCOMPARE(parseVersionTag(QStringLiteral("llama-cli ... b9553 (abcdef)")),
             QStringLiteral("b9553"));
}

void LlamaServerTest::versionTag_none()
{
    QCOMPARE(parseVersionTag(QStringLiteral("not a version output")), QString());
    QCOMPARE(parseVersionTag(QString()), QString());
}

void LlamaServerTest::environment_colorForcing()
{
    // The server only colorizes its log when it detects a terminal, and it
    // runs with piped output, so the environment must force colors on.
    const Utils::Environment env = serverProcessEnvironment(QString());
    QCOMPARE(env.value(QStringLiteral("LLAMA_ARG_LOG_COLORS")), QStringLiteral("on"));
    // The system environment is carried over (except the overridden keys).
    const QProcessEnvironment systemEnv = QProcessEnvironment::systemEnvironment();
    for (const QString &key : systemEnv.keys()) {
        if (key == QLatin1String("LLAMA_API_KEY")
            || key == QLatin1String("LLAMA_ARG_LOG_COLORS"))
            continue;
        // Skip spurious keys (e.g. the Windows cmd.exe "=C:" drive artifact);
        // real variable names never contain '='.
        if (key.contains(QLatin1Char('=')))
            continue;
        QCOMPARE(env.value(key), systemEnv.value(key));
    }
}

void LlamaServerTest::environment_apiKey()
{
    QCOMPARE(serverProcessEnvironment(QStringLiteral("secret")).value(QStringLiteral("LLAMA_API_KEY")),
             QStringLiteral("secret"));
    // No key: nothing is inserted (only assertable when the system has none).
    if (!QProcessEnvironment::systemEnvironment().contains(QStringLiteral("LLAMA_API_KEY")))
        QVERIFY(!serverProcessEnvironment(QString()).hasKey(QStringLiteral("LLAMA_API_KEY")));
}

void LlamaServerTest::connectAddress_wildcards()
{
    QCOMPARE(serverConnectAddress(QStringLiteral("0.0.0.0")), QStringLiteral("127.0.0.1"));
    QCOMPARE(serverConnectAddress(QStringLiteral("::")), QStringLiteral("127.0.0.1"));
}

void LlamaServerTest::connectAddress_unchanged()
{
    QCOMPARE(serverConnectAddress(QStringLiteral("127.0.0.1")), QStringLiteral("127.0.0.1"));
    QCOMPARE(serverConnectAddress(QStringLiteral("192.168.1.5")), QStringLiteral("192.168.1.5"));
    QCOMPARE(serverConnectAddress(QStringLiteral("localhost")), QStringLiteral("localhost"));
}

void LlamaServerTest::installScript_ok()
{
    // The pinned URL, a direct 200, a plausible size.
    QCOMPARE(verifyInstallScript(QUrl(installScriptUrl()), 200, 12345),
             InstallScriptVerdict::Ok);
    // An unknown Content-Length is fine; the body is size-checked when read.
    QCOMPARE(verifyInstallScript(QUrl(installScriptUrl()), 200, -1),
             InstallScriptVerdict::Ok);
}

void LlamaServerTest::installScript_httpError()
{
    QCOMPARE(verifyInstallScript(QUrl(installScriptUrl()), 404, 0),
             InstallScriptVerdict::HttpError);
    QCOMPARE(verifyInstallScript(QUrl(installScriptUrl()), 500, 0),
             InstallScriptVerdict::HttpError);
}

void LlamaServerTest::installScript_redirected()
{
    QCOMPARE(verifyInstallScript(QUrl(installScriptUrl()), 302, 0),
             InstallScriptVerdict::Redirected);
}

void LlamaServerTest::installScript_wrongUri()
{
    QCOMPARE(verifyInstallScript(QUrl(QStringLiteral("https://example.com/install.sh")), 200, 100),
             InstallScriptVerdict::WrongUri);
    // Same host, different path.
    QCOMPARE(verifyInstallScript(
                 QUrl(QStringLiteral("https://llama.app/other.sh")), 200, 100),
             InstallScriptVerdict::WrongUri);
}

void LlamaServerTest::installScript_tooLarge()
{
    QCOMPARE(verifyInstallScript(QUrl(installScriptUrl()), 200, 2 * 1024 * 1024),
             InstallScriptVerdict::TooLarge);
}

void LlamaServerTest::managedDirectory_installScriptLocation()
{
    // The managed directory is where the official install scripts leave the binary.
    if (Utils::HostOsInfo::isWindowsHost())
    {
        QString localAppData = qEnvironmentVariable("LOCALAPPDATA");
        if (localAppData.isEmpty())
            localAppData = QDir(QDir::homePath()).filePath(QStringLiteral("AppData/Local"));
        QCOMPARE(LlamaRuntime::managedDirectory(),
                 QDir(localAppData).filePath(QStringLiteral("Microsoft/WindowsApps")));
    }
    else
        QCOMPARE(LlamaRuntime::managedDirectory(),
                 QDir(QDir::homePath()).filePath(QStringLiteral(".llama-app")));
}

void LlamaServerTest::quant_standard()
{
    QCOMPARE(quantFromFileName(QStringLiteral("Qwen2.5-7B-Instruct-Q4_K_M.gguf")),
             QStringLiteral("Q4_K_M"));
    QCOMPARE(quantFromFileName(QStringLiteral("Llama-3-8B-Instruct-Q8_0.gguf")),
             QStringLiteral("Q8_0"));
    QCOMPARE(quantFromFileName(QStringLiteral("model.gguf")), QStringLiteral(""));
}

void LlamaServerTest::quant_udPrefix()
{
    // The UD- prefix belongs to the quant label, across the dash split.
    QCOMPARE(quantFromFileName(QStringLiteral("Llama-3.2-1B-UD-Q4_K_XL.gguf")),
             QStringLiteral("UD-Q4_K_XL"));
    QCOMPARE(quantFromFileName(QStringLiteral("UD-Q5_K_S.gguf")),
             QStringLiteral("UD-Q5_K_S"));
}

void LlamaServerTest::quant_iqMxfpF16()
{
    QCOMPARE(quantFromFileName(QStringLiteral("gemma-2b-IQ2_XXS.gguf")),
             QStringLiteral("IQ2_XXS"));
    QCOMPARE(quantFromFileName(QStringLiteral("GPT-OSS-20B-mxfp4.gguf")),
             QStringLiteral("mxfp4"));
    QCOMPARE(quantFromFileName(QStringLiteral("model-F16.gguf")), QStringLiteral("F16"));
    QCOMPARE(quantFromFileName(QStringLiteral("model-BF16.gguf")), QStringLiteral("BF16"));
    QCOMPARE(quantFromFileName(QStringLiteral("model-F32.gguf")), QStringLiteral("F32"));
}

void LlamaServerTest::quant_noQuant()
{
    QCOMPARE(quantFromFileName(QStringLiteral("my-model.gguf")), QString());
    QCOMPARE(quantFromFileName(QStringLiteral("")), QString());
}

void LlamaServerTest::quant_familyNamesAreNoQuant()
{
    // A "Q" only counts when followed by digits: family names must not be
    // mistaken for quants.
    QCOMPARE(quantFromFileName(QStringLiteral("Qwen2.5-0.5B-Instruct.gguf")), QString());
    QCOMPARE(quantFromFileName(QStringLiteral("QwQ-32B-Instruct.gguf")), QString());
    QCOMPARE(quantFromFileName(QStringLiteral("SmolLM2-360M-Instruct-Q4_0.gguf")),
             QStringLiteral("Q4_0"));
}

void LlamaServerTest::sameModelId_basic()
{
    QCOMPARE(sameModelId(QStringLiteral("repo"), QStringLiteral("repo")), true);
    // A bare id matches the repo:quant form of the same repo ...
    QCOMPARE(sameModelId(QStringLiteral("repo"), QStringLiteral("repo:Q4_K_M")), true);
    QCOMPARE(sameModelId(QStringLiteral("repo:Q4_K_M"), QStringLiteral("repo")), true);
    // ... but two different quants never match ...
    QCOMPARE(sameModelId(QStringLiteral("repo:Q4_K_M"), QStringLiteral("repo:Q8_0")), false);
    // ... and different repos never match.
    QCOMPARE(sameModelId(QStringLiteral("repo-a"), QStringLiteral("repo-b")), false);
    QCOMPARE(sameModelId(QStringLiteral("repo-a:Q4_K_M"), QStringLiteral("repo-b:Q4_K_M")),
             false);
    // Empty ids never match.
    QCOMPARE(sameModelId(QString(), QStringLiteral("repo")), false);
    QCOMPARE(sameModelId(QString(), QString()), true); // exact match wins
}

void LlamaServerTest::parseModels_full()
{
    const QByteArray json = R"({
        "data": [
            {
                "id": "Qwen2.5-7B-Instruct-Q4_K_M",
                "status": {"value": "loaded"},
                "context_length": 32768,
                "architecture": {"input_modalities": ["text", "image"]},
                "source": "local",
                "can_remove": false
            },
            {
                "id": "other",
                "status": {"value": "unloaded"},
                "source": "cache",
                "can_remove": true
            }
        ],
        "object": "list"
    })";
    const QList<ServerModel> models = parseModelsResponse(json);
    QCOMPARE(models.size(), 2);
    QCOMPARE(models.at(0).id, QStringLiteral("Qwen2.5-7B-Instruct-Q4_K_M"));
    QCOMPARE(models.at(0).status, QStringLiteral("loaded"));
    QCOMPARE(models.at(0).contextLength, 32768);
    QCOMPARE(models.at(0).inputModalities, (QStringList{QStringLiteral("text"),
                                                        QStringLiteral("image")}));
    QCOMPARE(models.at(0).source, QStringLiteral("local"));
    QVERIFY(!models.at(0).canRemove);
    QCOMPARE(models.at(1).id, QStringLiteral("other"));
    QCOMPARE(models.at(1).status, QStringLiteral("unloaded"));
    QCOMPARE(models.at(1).contextLength, 0);
    QVERIFY(models.at(1).inputModalities.isEmpty());
    QVERIFY(models.at(1).canRemove);
}

void LlamaServerTest::parseModels_skipsEmptyEntries()
{
    const QByteArray json = R"({"data": [{"id": ""}, {"id": "a"}, {"noId": true}]})";
    const QList<ServerModel> models = parseModelsResponse(json);
    QCOMPARE(models.size(), 1);
    QCOMPARE(models.at(0).id, QStringLiteral("a"));
}

void LlamaServerTest::parseModels_malformed()
{
    QVERIFY(parseModelsResponse(QByteArray()).isEmpty());
    QVERIFY(parseModelsResponse(QByteArrayLiteral("not json")).isEmpty());
    QVERIFY(parseModelsResponse(QByteArrayLiteral("{}")).isEmpty());
}

void LlamaServerTest::scanDir_topLevelFiles()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    touchFile(dir.filePath(QStringLiteral("Qwen2.5-7B-Instruct-Q4_K_M.gguf")));
    touchFile(dir.filePath(QStringLiteral("Llama-3-8B-Q8_0.gguf")));
    touchFile(dir.filePath(QStringLiteral("notes.txt")));

    const QList<ServerModel> models = scanModelsDirectory(dir.path());
    QCOMPARE(models.size(), 2);
    QCOMPARE(models.at(0).id, QStringLiteral("Llama-3-8B-Q8_0"));
    QCOMPARE(models.at(1).id, QStringLiteral("Qwen2.5-7B-Instruct-Q4_K_M"));
    QVERIFY(models.at(0).path.endsWith(QStringLiteral(".gguf")));
    QVERIFY(QFileInfo(models.at(0).path).exists());
}

void LlamaServerTest::scanDir_subdirectories()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    // A subdirectory is one model, listed by its name; the size is the sum
    // of the shards and the main file is the first one.
    const QString sub = dir.filePath(QStringLiteral("big-model"));
    QDir().mkpath(sub);
    touchFile(sub + QStringLiteral("/big-model-00001-of-00002.gguf"));
    touchFile(sub + QStringLiteral("/big-model-00002-of-00002.gguf"));
    touchFile(sub + QStringLiteral("/mmproj-big.gguf"));

    const QList<ServerModel> models = scanModelsDirectory(dir.path());
    QCOMPARE(models.size(), 1);
    QCOMPARE(models.at(0).id, QStringLiteral("big-model"));
    QCOMPARE(models.at(0).path,
             sub + QStringLiteral("/big-model-00001-of-00002.gguf"));

    // A directory without a model file is not a model.
    QDir().mkpath(dir.filePath(QStringLiteral("empty")));
    QCOMPARE(scanModelsDirectory(dir.path()).size(), 1);
}

void LlamaServerTest::scanDir_sidecarsSkipped()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    touchFile(dir.filePath(QStringLiteral("mmproj-Qwen2-VL.gguf")));
    touchFile(dir.filePath(QStringLiteral("Qwen2-VL-imatrix.dat")));
    touchFile(dir.filePath(QStringLiteral("mtp-draft.gguf")));
    touchFile(dir.filePath(QStringLiteral("model.gguf")));

    const QList<ServerModel> models = scanModelsDirectory(dir.path());
    QCOMPARE(models.size(), 1);
    QCOMPARE(models.at(0).id, QStringLiteral("model"));
}

void LlamaServerTest::scanDir_missingOrEmpty()
{
    QVERIFY(scanModelsDirectory(QStringLiteral("/nonexistent/llama-test-dir")).isEmpty());
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    QVERIFY(scanModelsDirectory(dir.path()).isEmpty());
}

void LlamaServerTest::formatSize_gb()
{
    // LL: 2 GiB and 12 GiB overflow a 32-bit int literal.
    QCOMPARE(formatByteSize(2LL * 1024 * 1024 * 1024), QStringLiteral("2 GB"));
    QCOMPARE(formatByteSize(4404019866), QStringLiteral("4.1 GB")); // 4.1 GiB
    QCOMPARE(formatByteSize(12LL * 1024 * 1024 * 1024), QStringLiteral("12 GB"));
}

void LlamaServerTest::formatSize_mb()
{
    QCOMPARE(formatByteSize(256 * 1024 * 1024), QStringLiteral("256 MB"));
    QCOMPARE(formatByteSize(1024 * 1024), QStringLiteral("1 MB"));
}

void LlamaServerTest::formatSize_unknown()
{
    QCOMPARE(formatByteSize(0), QStringLiteral("?"));
    QCOMPARE(formatByteSize(-1), QStringLiteral("?"));
}

void LlamaServerTest::sse_singleEvent()
{
    QString buffer;
    const QList<ModelSseEvent> events = parseModelSseChunk(
        buffer,
        QByteArrayLiteral(
            "data: {\"model\": \"m1\", \"event\": \"model_status\", "
            "\"data\": {\"status\": \"loaded\"}}\n\n"));
    QCOMPARE(events.size(), 1);
    QCOMPARE(events.at(0).event, QStringLiteral("model_status"));
    QCOMPARE(events.at(0).model, QStringLiteral("m1"));
    QCOMPARE(events.at(0).data.value("status").toString(), QStringLiteral("loaded"));
    QVERIFY(buffer.isEmpty());
}

void LlamaServerTest::sse_multipleEvents()
{
    QString buffer;
    const QList<ModelSseEvent> events = parseModelSseChunk(
        buffer,
        QByteArrayLiteral(
            "data: {\"model\": \"m1\", \"event\": \"download_progress\", "
            "\"data\": {\"progress\": {}}}\n\n"
            "data: {\"model\": \"m1\", \"event\": \"download_finished\"}\n\n"));
    QCOMPARE(events.size(), 2);
    QCOMPARE(events.at(0).event, QStringLiteral("download_progress"));
    QCOMPARE(events.at(1).event, QStringLiteral("download_finished"));
    // download_finished carries no "data" field.
    QVERIFY(events.at(1).data.isEmpty());
    QVERIFY(buffer.isEmpty());
}

void LlamaServerTest::sse_splitAcrossChunks()
{
    QString buffer;
    // The first chunk ends mid-block: nothing is complete yet.
    const QList<ModelSseEvent> first = parseModelSseChunk(
        buffer, QByteArrayLiteral("data: {\"model\": \"m1\", \"ev"));
    QVERIFY(first.isEmpty());
    QVERIFY(!buffer.isEmpty());
    // The second chunk completes the block.
    const QList<ModelSseEvent> second = parseModelSseChunk(
        buffer, QByteArrayLiteral("ent\": \"download_finished\"}\n\n"));
    QCOMPARE(second.size(), 1);
    QCOMPARE(second.at(0).event, QStringLiteral("download_finished"));
    QVERIFY(buffer.isEmpty());
}

void LlamaServerTest::sse_ignoresNonDataLines()
{
    QString buffer;
    // Comment / keep-alive lines carry no payload.
    const QList<ModelSseEvent> events =
        parseModelSseChunk(buffer, QByteArrayLiteral(": ping\n\n"
                                                     ": ping\ndata: {\"model\": \"*\", "
                                                     "\"event\": \"models_reload\"}\n\n"));
    QCOMPARE(events.size(), 1);
    QCOMPARE(events.at(0).event, QStringLiteral("models_reload"));
    QCOMPARE(events.at(0).model, QStringLiteral("*"));
}

void LlamaServerTest::sse_malformedJson()
{
    QString buffer;
    const QList<ModelSseEvent> events =
        parseModelSseChunk(buffer, QByteArrayLiteral("data: not json\n\n"));
    QVERIFY(events.isEmpty());
    QVERIFY(buffer.isEmpty());
}

void LlamaServerTest::progressTotals_multipleUrls()
{
    const QJsonObject data = QJsonDocument::fromJson(QByteArrayLiteral(
        "{\"progress\": {\"https://a/1\": {\"done\": 100, \"total\": 300}, "
        "\"https://a/2\": {\"done\": 50, \"total\": 200}}}"))
                                  .object();
    qint64 done = -1;
    qint64 total = -1;
    downloadProgressTotals(data, &done, &total);
    QCOMPARE(done, 150);
    QCOMPARE(total, 500);
}

void LlamaServerTest::progressTotals_empty()
{
    qint64 done = -1;
    qint64 total = -1;
    downloadProgressTotals(QJsonObject(), &done, &total);
    QCOMPARE(done, 0);
    QCOMPARE(total, 0);
}

void LlamaServerTest::catalog_full()
{
    const QByteArray json = R"([
        {
            "name": "GPT-OSS",
            "brand": "OpenAI",
            "description": "OpenAI's family",
            "license": "Apache 2.0",
            "featured": true,
            "sizes": [
                {
                    "name": "GPT-OSS 20B",
                    "params": "20B",
                    "builds": [
                        {"quant": "mxfp4", "size": "12.1 GB",
                         "sizeBytes": 12109566560,
                         "repo": "ggml-org/gpt-oss-20b-GGUF"}
                    ]
                }
            ]
        }
    ])";
    const QList<CatalogFamily> families = parseCatalog(json);
    QCOMPARE(families.size(), 1);
    const CatalogFamily &family = families.at(0);
    QCOMPARE(family.name, QStringLiteral("GPT-OSS"));
    QCOMPARE(family.brand, QStringLiteral("OpenAI"));
    QCOMPARE(family.description, QStringLiteral("OpenAI's family"));
    QCOMPARE(family.license, QStringLiteral("Apache 2.0"));
    QVERIFY(family.featured);
    QVERIFY(!family.nonCommercial);
    QCOMPARE(family.sizes.size(), 1);
    const CatalogSize &size = family.sizes.at(0);
    QCOMPARE(size.name, QStringLiteral("GPT-OSS 20B"));
    QCOMPARE(size.params, QStringLiteral("20B"));
    // No vision/audio flag: text only.
    QCOMPARE(size.inputModalities, (QStringList{QStringLiteral("text")}));
    QCOMPARE(size.builds.size(), 1);
    const CatalogBuild &build = size.builds.at(0);
    QCOMPARE(build.quant, QStringLiteral("mxfp4"));
    QCOMPARE(build.size, QStringLiteral("12.1 GB"));
    QCOMPARE(build.sizeBytes, 12109566560);
    QCOMPARE(build.repo, QStringLiteral("ggml-org/gpt-oss-20b-GGUF"));
}

void LlamaServerTest::catalog_modalitiesFromFlags()
{
    const QByteArray json = R"([
        {"name": "f", "sizes": [
            {"name": "s", "vision": true, "audio": true,
             "builds": [{"quant": "Q8_0", "size": "1 GB", "sizeBytes": 1,
                         "repo": "a/b"}]}
        ]}
    ])";
    const QList<CatalogFamily> families = parseCatalog(json);
    QCOMPARE(families.size(), 1);
    QCOMPARE(families.at(0).sizes.at(0).inputModalities,
             (QStringList{QStringLiteral("text"),
                          QStringLiteral("image"),
                          QStringLiteral("audio")}));
}

void LlamaServerTest::catalog_modalitiesExplicit()
{
    // An explicit modality list wins over the flags.
    const QByteArray json = R"([
        {"name": "f", "sizes": [
            {"name": "s", "audio": true, "inputModalities": ["text", "image"],
             "builds": [{"quant": "Q8_0", "size": "1 GB", "sizeBytes": 1,
                         "repo": "a/b"}]}
        ]}
    ])";
    const QList<CatalogFamily> families = parseCatalog(json);
    QCOMPARE(families.size(), 1);
    QCOMPARE(families.at(0).sizes.at(0).inputModalities,
             (QStringList{QStringLiteral("text"), QStringLiteral("image")}));
}

void LlamaServerTest::catalog_goodFirstModel()
{
    const QByteArray json = R"([
        {"name": "f", "sizes": [
            {"name": "s", "goodFirstModel": true,
             "builds": [{"quant": "Q4_K_M", "size": "1 GB", "sizeBytes": 1,
                         "repo": "a/b"}]}
        ]}
    ])";
    const QList<CatalogFamily> families = parseCatalog(json);
    QCOMPARE(families.size(), 1);
    QVERIFY(families.at(0).sizes.at(0).builds.at(0).goodFirstModel);
}

void LlamaServerTest::catalog_malformed()
{
    QVERIFY(parseCatalog(QByteArray()).isEmpty());
    QVERIFY(parseCatalog(QByteArrayLiteral("not json")).isEmpty());
    QVERIFY(parseCatalog(QByteArrayLiteral("{}")).isEmpty());
    // A family without sizes and a build without a repo are skipped.
    const QByteArray json = R"([
        {"name": "no sizes"},
        {"name": "f", "sizes": [
            {"name": "s", "builds": [{"quant": "Q8_0", "size": "1 GB"}]}
        ]}
    ])";
    QVERIFY(parseCatalog(json).isEmpty());
}

void LlamaServerTest::catalog_serverModelId()
{
    const QByteArray json = R"([
        {"name": "f", "sizes": [
            {"name": "s", "builds": [
                {"quant": "Q4_0", "size": "1 GB", "sizeBytes": 1, "repo": "a/b"},
                {"quant": "", "size": "1 GB", "sizeBytes": 1, "repo": "c/d"}
            ]}
        ]}
    ])";
    const QList<CatalogFamily> families = parseCatalog(json);
    QCOMPARE(families.size(), 1);
    QCOMPARE(families.at(0).sizes.at(0).builds.at(0).serverModelId(),
             QStringLiteral("a/b:Q4_0"));
    QCOMPARE(families.at(0).sizes.at(0).builds.at(1).serverModelId(),
             QStringLiteral("c/d"));
}

void LlamaServerTest::parseModels_failedLoad()
{
    // A failed load keeps the value "unloaded"; the problem is reported
    // next to it. An interrupted download is listed as "incomplete".
    const QByteArray json = R"({
        "data": [
            {
                "id": "org/repo:Q4_K_M",
                "status": {"value": "unloaded", "failed": true, "exit_code": -11},
                "source": "cache",
                "can_remove": true
            },
            {
                "id": "org/repo2:Q8_0",
                "status": {"value": "incomplete"},
                "source": "cache",
                "can_remove": true
            }
        ]
    })";
    const QList<ServerModel> models = parseModelsResponse(json);
    QCOMPARE(models.size(), 2);
    QVERIFY(models.at(0).failed);
    QCOMPARE(models.at(0).exitCode, -11);
    QCOMPARE(models.at(0).status, QStringLiteral("unloaded"));
    QVERIFY(!models.at(1).failed);
    QCOMPARE(models.at(1).exitCode, 0);
    QCOMPARE(models.at(1).status, QStringLiteral("incomplete"));
}

void LlamaServerTest::environment_hfToken()
{
    QCOMPARE(serverProcessEnvironment(QString(), QStringLiteral("hf_tok"))
                 .value(QStringLiteral("HF_TOKEN")),
             QStringLiteral("hf_tok"));
    // No token: nothing is inserted (only assertable when the system has none).
    if (!QProcessEnvironment::systemEnvironment().contains(QStringLiteral("HF_TOKEN")))
        QVERIFY(!serverProcessEnvironment(QString()).hasKey(QStringLiteral("HF_TOKEN")));
}

void LlamaServerTest::hfCacheDir_envResolution()
{
    QTemporaryDir tmp;
    QVERIFY(tmp.isValid());
    {
        CacheEnvGuard guard;
        // The default: ~/.cache/huggingface/hub. On Unix QDir::homePath()
        // follows $HOME; on Windows it comes from the profile (the shell
        // API) and ignores the environment, so compare against it there.
        qputenv("HOME", tmp.path().toUtf8());
#ifdef Q_OS_WIN
        QCOMPARE(hfHubCacheDir(),
                 QDir(QDir::homePath()).filePath(QStringLiteral(".cache/huggingface/hub")));
#else
        QCOMPARE(hfHubCacheDir(),
                 tmp.path() + QStringLiteral("/.cache/huggingface/hub"));
#endif
    }
    {
        CacheEnvGuard guard;
        qputenv("XDG_CACHE_HOME", tmp.path().toUtf8());
        QCOMPARE(hfHubCacheDir(), tmp.path() + QStringLiteral("/huggingface/hub"));
    }
    {
        CacheEnvGuard guard;
        qputenv("HF_HOME", tmp.path().toUtf8());
        QCOMPARE(hfHubCacheDir(), tmp.path() + QStringLiteral("/hub"));
    }
    {
        CacheEnvGuard guard;
        qputenv("HUGGINGFACE_HUB_CACHE", tmp.path().toUtf8());
        QCOMPARE(hfHubCacheDir(), tmp.path());
    }
    {
        CacheEnvGuard guard;
        qputenv("HF_HUB_CACHE", tmp.path().toUtf8());
        qputenv("XDG_CACHE_HOME", tmp.path().toUtf8());
        QCOMPARE(hfHubCacheDir(), tmp.path()); // HF_HUB_CACHE wins
    }
    {
        CacheEnvGuard guard;
        qputenv("LLAMA_CACHE", tmp.path().toUtf8());
        qputenv("HF_HUB_CACHE", tmp.path().toUtf8());
        QCOMPARE(hfHubCacheDir(), tmp.path()); // LLAMA_CACHE wins
    }
}

void LlamaServerTest::diskSpace_hugeRequirement()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    // No volume has 16 PiB free.
    const QString error = diskSpaceError(16LL * 1024 * 1024 * 1024 * 1024 * 1024,
                                         dir.path());
    QVERIFY(!error.isEmpty());
    QVERIFY(error.contains(QLatin1String("Not enough disk space")));
}

void LlamaServerTest::diskSpace_zeroRequirement()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    // An unknown size (0) has nothing to check against.
    QVERIFY(diskSpaceError(0, dir.path()).isEmpty());
    QVERIFY(diskSpaceError(-1, dir.path()).isEmpty());
}

void LlamaServerTest::classify_gated()
{
    const QString out = classifyDownloadFailure(QStringLiteral(
        "GET failed (401): access to this resource is disabled"));
    QVERIFY(out.contains(QLatin1String("401")));
    QVERIFY(out.contains(QLatin1String("gated")));
    QVERIFY(out.contains(QLatin1String("Hugging Face token")));
}

void LlamaServerTest::classify_notFound()
{
    const QString out = classifyDownloadFailure(QStringLiteral("GET failed (404): Not Found"));
    QVERIFY(out.contains(QLatin1String("404")));
    QVERIFY(out.contains(QLatin1String("does not exist")));
}

void LlamaServerTest::classify_rateLimit()
{
    const QString out = classifyDownloadFailure(QStringLiteral("HTTP status 429 Too Many Requests"));
    QVERIFY(out.contains(QLatin1String("429")));
    QVERIFY(out.contains(QLatin1String("rate-limit")));
}

void LlamaServerTest::classify_diskFull()
{
    const QString out = classifyDownloadFailure(QStringLiteral("write failed: No space left on device"));
    QVERIFY(out.contains(QLatin1String("Free up space")));
}

void LlamaServerTest::classify_network()
{
    const QString out = classifyDownloadFailure(QStringLiteral(
        "connection to huggingface.co timed out"));
    QVERIFY(out.contains(QLatin1String("network")));
}

void LlamaServerTest::classify_plain()
{
    QCOMPARE(classifyDownloadFailure(QStringLiteral("some other failure")),
             QStringLiteral("some other failure"));
}

void LlamaServerTest::classify_tokenizerNotAuth()
{
    // tokenizer must not trigger the gated-repo hint (word boundary).
    const QString in = QStringLiteral("failed to download the tokenizer file");
    QCOMPARE(classifyDownloadFailure(in), in);
}

void LlamaServerTest::integrity_expectedSha256()
{
    QTemporaryDir cache;
    QVERIFY(cache.isValid());
    const Utils::FilePath blobs = Utils::FilePath::fromString(cache.path()) / "blobs";
    QVERIFY(blobs.createDir());
    const Utils::FilePath snapshotDir = blobs.parentDir() / "snapshots" / "abc123";
    QVERIFY(snapshotDir.createDir());
    // The real layout: a relative symlink to ../../blobs/<lfs oid>.
    const QString sha =
        QStringLiteral("490e8b2163d5ce7f816b41960d8262b733a5edf3cd25b399ccdd1a548a9d2089");
    const Utils::FilePath blob = blobs / sha;
    QVERIFY(blob.writeFileContents(QByteArrayLiteral("data")).has_value());
    const Utils::FilePath snapshot = snapshotDir / "model.gguf";
    QVERIFY(blob.createSymLink(snapshot).has_value());
    QCOMPARE(expectedSha256For(snapshot.path()), sha);
    // A git object's 40-hex oid is not a content sha256: not verifiable.
    const QString git = QStringLiteral("72b34cd01fb85bcf75a1ed7eda28ca84eae77ca8");
    const Utils::FilePath smallBlob = blobs / git;
    QVERIFY(smallBlob.writeFileContents(QByteArrayLiteral("data")).has_value());
    const Utils::FilePath small = snapshotDir / "README.md";
    QVERIFY(smallBlob.createSymLink(small).has_value());
    QVERIFY(expectedSha256For(small.path()).isEmpty());
    // A plain file (no link to a blob) is not verifiable either.
    const Utils::FilePath plain = snapshotDir / "plain.gguf";
    QVERIFY(plain.writeFileContents(QByteArrayLiteral("data")).has_value());
    QVERIFY(expectedSha256For(plain.path()).isEmpty());
}

void LlamaServerTest::integrity_contentSizeOf()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const Utils::FilePath blob = Utils::FilePath::fromString(dir.path()) / "blob";
    QVERIFY(blob.writeFileContents(QByteArrayLiteral("0123456789")).has_value());
    // The progress total must be the content size even through a symlink:
    // QFileInfo::size() reports 0 for it on Windows.
    const Utils::FilePath link = Utils::FilePath::fromString(dir.path()) / "model.gguf";
    QVERIFY(blob.createSymLink(link).has_value());
    QCOMPARE(contentSizeOf(link.path()), qint64(10));
    QCOMPARE(contentSizeOf(blob.path()), qint64(10));
    QCOMPARE(contentSizeOf((link.parentDir() / QStringLiteral("gone")).path()), qint64(0));
}

void LlamaServerTest::integrity_localPathForUrl()
{
    QTemporaryDir cache;
    QVERIFY(cache.isValid());
    const QString repoDir = cache.filePath(QStringLiteral("models--org--repo"));
    QDir().mkpath(repoDir + QStringLiteral("/refs"));
    QDir().mkpath(repoDir + QStringLiteral("/snapshots/abc123/sub"));
    {
        QFile ref(repoDir + QStringLiteral("/refs/main"));
        QVERIFY(ref.open(QFile::WriteOnly));
        ref.write("abc123\n");
    }
    touchFile(repoDir + QStringLiteral("/snapshots/abc123/model-Q4_K_M.gguf"));
    touchFile(repoDir + QStringLiteral("/snapshots/abc123/sub/other.gguf"));

    QCOMPARE(localPathForResolveUrl(
                 QUrl(QStringLiteral("https://huggingface.co/org/repo/resolve/main/model-Q4_K_M.gguf")),
                 cache.path()),
             repoDir + QStringLiteral("/snapshots/abc123/model-Q4_K_M.gguf"));
    QCOMPARE(localPathForResolveUrl(
                 QUrl(QStringLiteral("https://huggingface.co/org/repo/resolve/main/sub/other.gguf")),
                 cache.path()),
             repoDir + QStringLiteral("/snapshots/abc123/sub/other.gguf"));
    // A missing file does not resolve; a mirror host does (same cache layout).
    QVERIFY(localPathForResolveUrl(
                QUrl(QStringLiteral("https://huggingface.co/org/repo/resolve/main/nope.gguf")),
                cache.path())
                .isEmpty());
    QCOMPARE(localPathForResolveUrl(
                 QUrl(QStringLiteral(
                     "https://hf-mirror.example.org/org/repo/resolve/main/sub/other.gguf")),
                 cache.path()),
             repoDir + QStringLiteral("/snapshots/abc123/sub/other.gguf"));
}

void LlamaServerTest::integrity_localPathFallbackWithoutRefs()
{
    QTemporaryDir cache;
    QVERIFY(cache.isValid());
    const QString repoDir = cache.filePath(QStringLiteral("models--org--repo"));
    QDir().mkpath(repoDir + QStringLiteral("/snapshots/def456"));
    touchFile(repoDir + QStringLiteral("/snapshots/def456/model.gguf"));
    // No refs/main: the snapshot that contains the file is used.
    QCOMPARE(localPathForResolveUrl(
                 QUrl(QStringLiteral("https://huggingface.co/org/repo/resolve/main/model.gguf")),
                 cache.path()),
             repoDir + QStringLiteral("/snapshots/def456/model.gguf"));
}

void LlamaServerTest::integrity_sha256OfFile()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString path = dir.filePath(QStringLiteral("data.bin"));
    {
        QFile file(path);
        QVERIFY(file.open(QFile::WriteOnly));
        file.write("hello");
    }
    // sha256("hello").
    QCOMPARE(sha256OfFile(path),
             QStringLiteral("2cf24dba5fb0a30e26e83b2ac5b9e29e1b161e5c1fa7425e73043362938b9824"));
    QVERIFY(sha256OfFile(dir.filePath(QStringLiteral("missing"))).isEmpty());
    // The progress callback gets (bytes read, total size), cumulative to the end.
    {
        const QString big = dir.filePath(QStringLiteral("big.bin"));
        QFile file(big);
        QVERIFY(file.open(QFile::WriteOnly));
        file.resize(3 * 1024 * 1024); // sparse: size without content
        qint64 lastRead = 0;
        qint64 total = -1;
        const QString sha = sha256OfFile(big, [&lastRead, &total](qint64 read, qint64 size) {
            QVERIFY(read > lastRead);
            lastRead = read;
            total = size;
        });
        QVERIFY(!sha.isEmpty());
        QCOMPARE(lastRead, qint64(3 * 1024 * 1024));
        QCOMPARE(total, qint64(3 * 1024 * 1024));
    }
}

void LlamaServerTest::integrity_quantFromPath()
{
    QCOMPARE(quantFromPath(QStringLiteral("model-Q4_K_M.gguf")),
             QStringLiteral("Q4_K_M"));
    // Per-quant subdirectories match too.
    QCOMPARE(quantFromPath(QStringLiteral("Q8_0/model.gguf")), QStringLiteral("Q8_0"));
    QCOMPARE(quantFromPath(QStringLiteral("model.gguf")), QString());
}

void LlamaServerTest::integrity_parallelVerify()
{
    // End-to-end run of the parallel hashing path: a fake HF cache with two
    // hashable files plus one plain (not verifiable) one.
    QTemporaryDir cache;
    QVERIFY(cache.isValid());
    const QString repoDir = cache.filePath(QStringLiteral("models--org--repo"));
    QDir().mkpath(repoDir + QStringLiteral("/refs"));
    QDir().mkpath(repoDir + QStringLiteral("/snapshots/abc123"));
    QDir().mkpath(repoDir + QStringLiteral("/blobs"));
    {
        QFile ref(repoDir + QStringLiteral("/refs/main"));
        QVERIFY(ref.open(QFile::WriteOnly));
        ref.write("abc123\n");
    }

    const auto shaOf = [](const QByteArray &content) {
        return QString::fromLatin1(
            QCryptographicHash::hash(content, QCryptographicHash::Sha256).toHex());
    };
    const auto addFile = [&](const QString &name, const QByteArray &content) {
        const Utils::FilePath blob =
            Utils::FilePath::fromString(repoDir + QStringLiteral("/blobs/")) / shaOf(content);
        QVERIFY(blob.writeFileContents(content).has_value());
        const Utils::FilePath snapshot =
            Utils::FilePath::fromString(repoDir + QStringLiteral("/snapshots/abc123/")) / name;
        QVERIFY(blob.createSymLink(snapshot).has_value());
    };

    CacheEnvGuard guard;
    qputenv("LLAMA_CACHE", cache.path().toUtf8());

    // A good cache: both hashable files pass, the plain one is skipped.
    addFile(QStringLiteral("model-a.gguf"), QByteArrayLiteral("aaa"));
    addFile(QStringLiteral("model-b.gguf"), QByteArrayLiteral("bbb"));
    touchFile(repoDir + QStringLiteral("/snapshots/abc123/plain.gguf"));

    {
        ModelIntegrity integrity;
        int finishedCount = 0;
        ModelIntegrity::Result result{};
        QString message;
        int progressCount = 0;
        QObject::connect(&integrity, &ModelIntegrity::finished,
                         [&](const QString &, ModelIntegrity::Result r, const QString &msg, bool) {
                             ++finishedCount;
                             result = r;
                             message = msg;
                         });
        QObject::connect(&integrity, &ModelIntegrity::progress,
                         [&](const QString &, const ModelIntegrity::Progress &) { ++progressCount; });
        QVERIFY(integrity.verifyModel(QStringLiteral("org/repo")));
        QTRY_COMPARE_WITH_TIMEOUT(finishedCount, 1, 10000);
        QCOMPARE(result, ModelIntegrity::Result::Passed);
        QVERIFY2(message.contains(QStringLiteral("2 file(s) verified")),
                 qPrintable(message));
        QVERIFY(!integrity.isChecking());
        // >= 1 is guaranteed by the initial emit; intermediate percents are not
        // observable with fixtures this small.
        QVERIFY(progressCount > 0);
    }

    // Corrupting one blob's content fails the check (the blob is named after
    // the sha256 the snapshot expects, so only the content diverges).
    {
        const Utils::FilePath blob =
            Utils::FilePath::fromString(repoDir + QStringLiteral("/blobs/"))
            / shaOf(QByteArrayLiteral("bbb"));
        QVERIFY(blob.writeFileContents(QByteArrayLiteral("wrong")).has_value());

        ModelIntegrity integrity;
        int finishedCount = 0;
        ModelIntegrity::Result result{};
        QString message;
        QObject::connect(&integrity, &ModelIntegrity::finished,
                         [&](const QString &, ModelIntegrity::Result r, const QString &msg, bool) {
                             ++finishedCount;
                             result = r;
                             message = msg;
                         });
        QVERIFY(integrity.verifyModel(QStringLiteral("org/repo")));
        QTRY_COMPARE_WITH_TIMEOUT(finishedCount, 1, 10000);
        QCOMPARE(result, ModelIntegrity::Result::Failed);
        QVERIFY2(message.contains(QStringLiteral("model-b.gguf"))
                     && message.contains(QStringLiteral("sha256 does not match")),
                 qPrintable(message));
        // The re-download removes only the broken file, not the intact one.
        QCOMPARE(integrity.brokenFilesFor(QStringLiteral("org/repo")),
                 QStringList{repoDir + QStringLiteral("/snapshots/abc123/model-b.gguf")});
        QCOMPARE(integrity.brokenFilesFor(QStringLiteral("org/other")), QStringList());
    }

    // An unreadable file fails the check but is not claimed corrupt (the read
    // failure may be transient): the broken-file list stays empty.
    {
        const QString blobPath =
            repoDir + QStringLiteral("/blobs/") + shaOf(QByteArrayLiteral("bbb"));
        // Both read encodings must go: QFile::permissions() returns ReadOwner
        // and ReadUser, and either one maps to S_IRUSR.
        const QFile::Permissions noRead = ~(QFile::ReadOwner | QFile::ReadUser);
        QVERIFY(QFile::setPermissions(blobPath, QFile::permissions(blobPath) & noRead));
        {
            QFile probe(blobPath);
            if (probe.open(QIODevice::ReadOnly)) { // e.g. running as root: chmod is no barrier
                probe.close();
                QVERIFY(QFile::setPermissions(blobPath,
                                              QFile::permissions(blobPath)
                                                  | (QFile::ReadOwner | QFile::ReadUser)));
                QSKIP("The file is still readable; cannot test the read failure.");
            }
        }

        ModelIntegrity integrity;
        int finishedCount = 0;
        ModelIntegrity::Result result{};
        QString message;
        QObject::connect(&integrity, &ModelIntegrity::finished,
                         [&](const QString &, ModelIntegrity::Result r, const QString &msg, bool) {
                             ++finishedCount;
                             result = r;
                             message = msg;
                         });
        QVERIFY(integrity.verifyModel(QStringLiteral("org/repo")));
        QTRY_COMPARE_WITH_TIMEOUT(finishedCount, 1, 10000);
        QCOMPARE(result, ModelIntegrity::Result::Failed);
        QVERIFY2(message.contains(QStringLiteral("could not be read")),
                 qPrintable(message));
        QCOMPARE(integrity.brokenFilesFor(QStringLiteral("org/repo")), QStringList());
        QVERIFY(QFile::setPermissions(blobPath,
                                      QFile::permissions(blobPath)
                                          | (QFile::ReadOwner | QFile::ReadUser)));
    }

    // Repairing the blob and re-checking clears the broken-file list.
    {
        const Utils::FilePath blob =
            Utils::FilePath::fromString(repoDir + QStringLiteral("/blobs/"))
            / shaOf(QByteArrayLiteral("bbb"));
        QVERIFY(blob.writeFileContents(QByteArrayLiteral("bbb")).has_value());

        ModelIntegrity integrity;
        int finishedCount = 0;
        QObject::connect(&integrity, &ModelIntegrity::finished,
                         [&](const QString &, ModelIntegrity::Result, const QString &, bool) {
                             ++finishedCount;
                         });
        QVERIFY(integrity.verifyModel(QStringLiteral("org/repo")));
        QTRY_COMPARE_WITH_TIMEOUT(finishedCount, 1, 10000);
        QCOMPARE(integrity.brokenFilesFor(QStringLiteral("org/repo")), QStringList());
    }
}

void LlamaServerTest::hostMemory_budget()
{
    // The macOS app's formula: min(0.75*RAM - 1 GiB slack, RAM - 4 GiB OS floor).
    const qint64 gib = qint64(1) * 1024 * 1024 * 1024;
    // 8 GB: min(6 - 1, 8 - 4) = 4 GB (the macOS app's worked example).
    QCOMPARE(budgetFromTotalMemoryBytes(8 * gib), 4 * gib);
    // 16 GB: min(12 - 1, 16 - 4) = 11 GB.
    QCOMPARE(budgetFromTotalMemoryBytes(16 * gib), 11 * gib);
    // 4 GB: the RAM limb collapses to 0.
    QCOMPARE(budgetFromTotalMemoryBytes(4 * gib), qint64(0));
    // Unknown total: no budget.
    QCOMPARE(budgetFromTotalMemoryBytes(0), qint64(0));
    QCOMPARE(budgetFromTotalMemoryBytes(-1), qint64(0));
    // The weight estimate: file size x 1.05.
    QCOMPARE(estimatedWeightBytes(1000), qint64(1050));
    QCOMPARE(estimatedWeightBytes(0), qint64(0));
    // The machine itself reports something sane (a machine with <= 4 GiB RAM
    // legitimately has a 0 budget - the OS floor swallows it - so only judge
    // when there is something to budget).
    const qint64 total = totalPhysicalMemoryBytes();
    if (total > 4 * gib) {
        QVERIFY(hostMemoryBudgetBytes() > 0);
        QVERIFY(hostMemoryBudgetBytes() <= total);
    }
}

void LlamaServerTest::hostMemory_fitTiers()
{
    // The Windows app's verdict tiers: Fits <= 90%, MightFit <= 125%, NoWay past.
    QCOMPARE(classifyFit(900, 1000), FitLevel::Fits);
    QCOMPARE(classifyFit(1000, 1000), FitLevel::MightFit);
    QCOMPARE(classifyFit(1250, 1000), FitLevel::MightFit);
    QCOMPARE(classifyFit(1251, 1000), FitLevel::NoWay);
    // Unknowns never judge.
    QCOMPARE(classifyFit(0, 1000), FitLevel::Unknown);
    QCOMPARE(classifyFit(1000, 0), FitLevel::Unknown);
    // The file-size convenience applies the 1.05 weight overhead first.
    QCOMPARE(fitLevelForFileBytes(858, 1000), FitLevel::Fits);   // 858*1.05 = 900.9 -> 900
    QCOMPARE(fitLevelForFileBytes(859, 1000), FitLevel::MightFit); // 859*1.05 = 901.95 -> 901
    QCOMPARE(modelFitLevel(0), FitLevel::Unknown);
}

void LlamaServerTest::hostMemory_listDevicesParsing()
{
    QList<ComputeDevice> devices;
    // No device section: a failed probe (or a binary without the flag).
    QVERIFY(!parseListDevicesOutput("llama-server: unknown command\n", devices));
    QVERIFY(devices.isEmpty());
    // A CPU-only machine: a successful probe with an empty device list.
    QVERIFY(parseListDevicesOutput("Available devices:\n  (none)\n", devices));
    QVERIFY(devices.isEmpty());
    // Device lines ("Name: Description (total MiB, free MiB free)"), with a
    // banner before the section. The device name may contain its own
    // parentheses ("AMD Radeon(TM) 8060S Graphics" - the real Strix Halo
    // output): the memory pair is the LAST one on the line.
    const QByteArray output =
            "ggml_vulkan: Some banner line\n"
            "Available devices:\n"
            "  NVIDIA GeForce RTX 4060 Ti: NVIDIA GeForce RTX 4060 Ti (15944 MiB, 14143 MiB free)\n"
            "  Vulkan0: AMD Radeon(TM) 8060S Graphics (131072 MiB, 118000 MiB free)\n";
    QVERIFY(parseListDevicesOutput(output, devices));
    QCOMPARE(devices.size(), 2);
    QCOMPARE(devices[0].totalBytes, qint64(15944) * 1024 * 1024);
    QCOMPARE(devices[0].freeBytes, qint64(14143) * 1024 * 1024);
    QCOMPARE(devices[1].totalBytes, qint64(131072) * 1024 * 1024);
    QCOMPARE(devices[1].freeBytes, qint64(118000) * 1024 * 1024);
}

void LlamaServerTest::hostMemory_deviceBudget()
{
    const qint64 gib = qint64(1) * 1024 * 1024 * 1024;
    // No device info: the RAM formula stands.
    QCOMPARE(budgetFromDeviceAndMemory(16 * gib, 0), budgetFromTotalMemoryBytes(16 * gib));
    // Unified memory (Strix Halo): the device reports the shared pool above
    // the RAM budget - the larger wins, no double-counting.
    QCOMPARE(budgetFromDeviceAndMemory(128 * gib, 100 * gib), 100 * gib);
    // dGPU: the free VRAM is below the RAM budget, which covers partial offload.
    QCOMPARE(budgetFromDeviceAndMemory(32 * gib, 8 * gib), budgetFromTotalMemoryBytes(32 * gib));
    // Unknown RAM with devices: the device memory stands on its own.
    QCOMPARE(budgetFromDeviceAndMemory(0, 24 * gib), 24 * gib);
}

void LlamaServerTest::hostMemory_probeFakeBinary()
{
#if defined(Q_OS_WIN) || defined(Q_OS_MACOS)
    // The device probe is a Linux/Windows-only path, and the fake binary is a
    // POSIX shell script.
    QSKIP("The fake-binary probe test runs on Linux only");
#else
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString script = dir.filePath(QStringLiteral("fake-llama"));
    QFile file(script);
    QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Text));
    // The app-managed launcher form: only `cli --list-devices` prints the
    // device section, so the probe must fall back to the second form.
    file.write("#!/bin/sh\n"
               "if [ \"$1\" = \"cli\" ]; then\n"
               "  echo 'Available devices:'\n"
               "  echo '  Fake: Fake Accelerator (2048 MiB, 1536 MiB free)'\n"
               "  exit 0\n"
               "fi\n"
               "echo 'unknown command'\n");
    file.close();
    QVERIFY(QFile::setPermissions(script, QFileDevice::ReadOwner | QFileDevice::WriteOwner
                                          | QFileDevice::ExeOwner | QFileDevice::ReadGroup
                                          | QFileDevice::ExeGroup | QFileDevice::ReadOther
                                          | QFileDevice::ExeOther));
    const QList<ComputeDevice> devices = computeDevicesForLlamaBinary(script);
    QCOMPARE(devices.size(), 1);
    QCOMPARE(devices[0].totalBytes, qint64(2048) * 1024 * 1024);
    QCOMPARE(devices[0].freeBytes, qint64(1536) * 1024 * 1024);
    // Cached per path: the second call does not re-probe.
    QCOMPARE(computeDevicesForLlamaBinary(script), devices);
    // An empty path is never probed.
    QVERIFY(computeDevicesForLlamaBinary(QString()).isEmpty());
    // A missing binary fails open (and the failure is cached for that path).
    QVERIFY(computeDevicesForLlamaBinary(dir.filePath(QStringLiteral("nope"))).isEmpty());
#endif
}

QTEST_GUILESS_MAIN(LlamaServerTest)
#include "llamaserver_test.moc"
