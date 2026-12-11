#include <QTextDocument>
#include <QtTest/QtTest>

#include "fimsuggestion.h"

using namespace LlamaCpp;

class FimSuggestionTest : public QObject
{
    Q_OBJECT

private slots:
    void renderedTextMatchesCursor_prefix();
    void renderedTextMatchesCursor_diverging();
    void renderedTextMatchesCursor_caseInsensitive();
    void renderedTextMatchesCursor_emptyRendered();
    void renderedTextMatchesCursor_cursorBeforeStart();
    void renderedTextMatchesCursor_lineGone();
    void renderedTextMatchesCursor_multiline();
};

void FimSuggestionTest::renderedTextMatchesCursor_prefix()
{
    QTextDocument doc;
    doc.setPlainText("hello world");
    // Cursor after "hello " - still a prefix of the rendered suggestion.
    QVERIFY(Fim::renderedTextMatchesCursor("hello world", &doc, 1, 6));
    QVERIFY(Fim::renderedTextMatchesCursor("hello world", &doc, 1, 0));
    QVERIFY(Fim::renderedTextMatchesCursor("hello world", &doc, 1, 11));
}

void FimSuggestionTest::renderedTextMatchesCursor_diverging()
{
    QTextDocument doc;
    doc.setPlainText("hello worX");
    QVERIFY(!Fim::renderedTextMatchesCursor("hello world", &doc, 1, 10));
}

void FimSuggestionTest::renderedTextMatchesCursor_caseInsensitive()
{
    QTextDocument doc;
    doc.setPlainText("Hello ");
    // Same comparison as TextSuggestion::filterSuggestions(): case-insensitive.
    QVERIFY(Fim::renderedTextMatchesCursor("hello world", &doc, 1, 6));
}

void FimSuggestionTest::renderedTextMatchesCursor_emptyRendered()
{
    QTextDocument doc;
    doc.setPlainText("hello");
    QVERIFY(!Fim::renderedTextMatchesCursor(QString(), &doc, 1, 5));
}

void FimSuggestionTest::renderedTextMatchesCursor_cursorBeforeStart()
{
    QTextDocument doc;
    doc.setPlainText("first\nhello world");
    // Cursor on the line before the suggestion's start line.
    QVERIFY(!Fim::renderedTextMatchesCursor("hello world", &doc, 2, 5));
}

void FimSuggestionTest::renderedTextMatchesCursor_lineGone()
{
    QTextDocument doc;
    doc.setPlainText("only one line");
    QVERIFY(!Fim::renderedTextMatchesCursor("hello world", &doc, 2, 0));
}

void FimSuggestionTest::renderedTextMatchesCursor_multiline()
{
    QTextDocument doc;
    doc.setPlainText("int x = 1;\nint y = 2;");
    // Cursor mid-second-line; selectedText() joins blocks with '\n' like the
    // rendered text does.
    QVERIFY(Fim::renderedTextMatchesCursor("int x = 1;\nint y = 2;\n", &doc, 1, 20));
    QVERIFY(!Fim::renderedTextMatchesCursor("int x = 1;\nint z = 2;", &doc, 1, 20));
}

QTEST_MAIN(FimSuggestionTest)

#include "fimsuggestion_test.moc"
