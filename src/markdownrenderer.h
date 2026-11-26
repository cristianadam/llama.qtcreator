#pragma once

#include <QByteArray>
#include <QColor>
#include <QFont>
#include <QHash>
#include <QImage>
#include <QList>
#include <QMap>
#include <QStack>
#include <QTextBlock>
#include <QTextBlockFormat>
#include <QTextBrowser>
#include <QTextCharFormat>
#include <QTextCursor>
#include <QTextDocument>
#include <QTextList>
#include <QTextListFormat>
#include <QTextTable>
#include <QVector>

#include <3rdparty/markus/markus.h>

class QFrame;

namespace LlamaCpp {

class MarkdownRenderer : public QTextBrowser
{
    Q_OBJECT
public:
    explicit MarkdownRenderer(QWidget *parent = nullptr);
    ~MarkdownRenderer() override;

    enum ColorRole {
        TextForeground,
        BlockquoteLine,
        BlockquoteText,
        HorizontalRuler,
        TableBorder,
        TableOddRow,
        TableEvenRow,
        CodeBlockBackground,
        CodeBlockBorder,
        InlineCodeBackground,
        Link,
    };

    static const int DetailsSectionIdProp = QTextFormat::UserProperty;
    static const int DetailsToggleBlockProp = QTextFormat::UserProperty + 1;
    static const int DetailsSummaryTextProp = QTextFormat::UserProperty + 2;
    static const int BlockCodeIdProp = QTextFormat::UserProperty + 3;
    static const int HorizontalRulerIdProp = QTextFormat::UserProperty + 4;
    // Indent level of a non-quoted <details> body (tool output). Used by the
    // code-block overlay geometry, mirroring the BlockQuoteLevel adjustment.
    static const int DetailsBodyIndentProp = QTextFormat::UserProperty + 5;
    // Set on the placeholder block of a mermaid diagram that is still being
    // rendered: holds the pending key that onMermaidRendered() looks up to
    // swap the spinner for the finished picture (or to remove it on error).
    static const int MermaidPendingKeyProp = QTextFormat::UserProperty + 6;

    static constexpr QChar ZeroWidthSpace = QChar(L'\u200b');

    // A rendered diagram SVG persisted with its message (Message.extra), so a
    // reopen skips re-rendering. Reuse only when \a context matches.
    struct DiagramSvg
    {
        QByteArray svg;
        QString context;
        double width = 0; // math only: re-boxed image size in px
        double height = 0;
    };

    // Cache keys, derived from the diagram source only (not from the
    // per-render URL), so the persisted entries can be matched again when
    // the message is re-rendered or exported.
    static QString mermaidDiagramKey(const QString &source);
    static QString katexDiagramKey(const QString &tex, bool display);

    // The diagram SVGs (mermaid diagrams, math) persisted with a message
    // ("diagram" entries in its extra field), keyed as the renderer keys
    // them.
    static QMap<QString, DiagramSvg> diagramSvgsFromExtra(const QList<QVariantMap> &extra);

    // Embeds persisted diagram SVGs into a Markdown export: mermaid blocks become
    // <details> sections and math spans become inline SVGs; uncached ones stay as is.
    static QString embedDiagramSvgs(QString content, const QMap<QString, DiagramSvg> &diagrams);

    // Seeds the persistent diagram cache (from Message.extra). Entries are
    // consulted before the render engines and survive reset().
    void seedDiagramCache(const QString &key, const DiagramSvg &entry);

    // Feed the full markdown buffer rendered so far. Only the suffix that is
    // new compared to the previous buffer is parsed; if the buffer diverged
    // (e.g. thinking sections rewritten) the renderer resets and re-renders.
    void feed(const QByteArray &buffer);
    void finish();
    void reset();

    void setColor(ColorRole role, const QColor &color);
    QColor color(ColorRole role) const;
    void setColorPalette(const QHash<ColorRole, QColor> &palette);
    void setBaseFont(const QFont &font);
    void setMonoFont(const QFont &font);
    void setBaseFontFamily(const QString &family);
    void setBaseFontSize(int pointSize);

    bool expandDetailsByDefault() const;
    void setExpandDetailsByDefault(bool newExpandDetailsByDefault);

    bool collapseToolCallsByDefault() const;
    void setCollapseToolCallsByDefault(bool newCollapseToolCallsByDefault);

    QByteArray buffer() const;
    void setBuffer(const QByteArray &newBuffer);

    // Raw SVG stored for a "llamasvg://" image URL (see renderSvgCodeBlock);
    // empty for unknown or foreign URLs.  MarkdownLabel::loadResource() turns
    // it into pixels.
    QByteArray svgContentForUrl(const QUrl &url) const;

    //! Scales \a image to fit \a maxWidth (height capped at 600 px), rasterized
    //! at \a devicePixelRatio; big down-scales use halving steps + a smooth pass.
    static QImage scaledImageForDisplay(const QImage &image, double maxWidth,
                                        qreal devicePixelRatio);

signals:
    void copyClicked(const QString &verbatim, const QString &formattedCode);

    // A diagram SVG was freshly rendered (not served from the persistent
    // cache): the chat UI persists it with the message (Message.extra) so
    // the next render - conversation reopen, export - can reuse it.
    void diagramRendered(const QString &key, const DiagramSvg &svg);

protected:
    void paintEvent(QPaintEvent *ev) override;
    void mousePressEvent(QMouseEvent *ev) override;
    void resizeEvent(QResizeEvent *event) override;

    // Called when a document change can alter its height. The base re-lays out
    // this widget; MarkdownLabel also invalidates ancestor height-for-width caches.
    virtual void notifyGeometryChanged();

private:
    struct ListState
    {
        QTextListFormat fmt;
        QTextList *list = nullptr;
    };
    struct TableState
    {
        QTextTable *qtTable = nullptr;
        int columns = 0;
        QVector<Qt::Alignment> colAlign;
        bool header = false;
        int curRow = 0;
        int curCol = -1;
    };

    // Render the finalized top-level blocks delivered by the streaming parser.
    void renderBlocks(const markus::Document &doc, size_t first, size_t last);
    void renderBlock(const markus::Document &doc, const markus::BlockNode &node);
    void renderBlockIds(const markus::Document &doc,
                        const std::pmr::vector<markus::BlockNodeId> &ids);
    void renderInlines(const markus::Document &doc,
                       const std::pmr::vector<markus::InlineNodeId> &ids);
    void renderInline(const markus::Document &doc, markus::InlineNodeId id);
    // Render a balanced inline-HTML element with one insertHtml so Qt keeps it
    // intact; sets \a outEnd to the nodes consumed. False means per-node fallback.
    bool renderInlineHtmlElement(const markus::Document &doc,
                                 const std::pmr::vector<markus::InlineNodeId> &ids,
                                 size_t start, size_t &outEnd);

    // Re-render the parser's held-back tail (the block that may still grow),
    // so in-progress paragraphs, code blocks and <details> sections stream
    // live instead of waiting for their terminator.
    void renderPendingTail();
    void clearTailRegion();
    void pruneStaleCodeBlocks();
    int documentEndPosition() const;

    void beginBlock();
    void handleHeading(int level);
    void leaveHeading();
    void handleParagraph();
    void handleBlockQuote();
    void leaveBlockQuote();
    void handleCodeBlock(const markus::CodeBlock &code);
    // Renders a code block as (optionally highlighted) source text, i.e. the
    // regular code view.
    void renderCodeBlockText(const markus::CodeBlock &code);
    // Render a complete SVG code block as a <details> section (picture in the
    // header, source in the body). False falls back to the regular code view.
    bool renderSvgCodeBlock(const markus::CodeBlock &code);
    // Same for a complete ```mermaid code block, rendered through the
    // MermaidEngine (QuickJS + mermaid.js). Returns false while the block is
    // still streaming or when the diagram is invalid.
    bool renderMermaidCodeBlock(const markus::CodeBlock &code);
    // Shared <details> layout for SVG/mermaid blocks: picture in the collapsed
    // header, source in the body. \a svg serves the image; \a pendingKey tags in-flight.
    bool renderDiagramAsDetails(const markus::CodeBlock &code, const QByteArray &svg,
                                const QString &imageUrl, const QString &summaryText,
                                const std::string &bodyInfoString = "xml",
                                const QString &pendingKey = QString());
    // The async render finished for \a key: \a svg is the picture, or empty on
    // failure. Swaps the spinner for the picture, or removes the placeholder.
    void onMermaidRendered(const QString &key, const QByteArray &svg);
    // The ordinal id of the next <details> section; tail sections get the
    // stable ids they will have once finalized, so user expand/collapse
    // choices survive tail re-renders.
    int nextDetailsId();
    // Sets the left margin/indent (and quote/details/list tags) on \a fmt so
    // the block lines up with the surrounding code blocks.
    void applyHorizontalIndent(QTextBlockFormat &fmt) const;
    void handleThematicBreak();
    void handleList(const markus::List &list);
    void leaveList();
    void handleItem(const markus::ListItem &item);
    void renderDetails(const markus::Document &doc, const markus::DetailsBlock &details);
    void renderGenericHtmlBlock(const markus::HtmlBlock &block);
    void renderTable(const markus::Document &doc, const markus::Table &table);
    void renderImage(const markus::Image &img);
    // Renders a LaTeX math span ($...$ or $$...$$) as an inline SVG image
    // via the KaTeXEngine; falls back to the verbatim source on failure.
    void renderMath(const markus::Math &math);
    void handleEmph();
    void handleStrong();
    void handleStrikethrough();
    void handleInlineCode();
    void handleLink(const markus::Link &link);
    void popCharFormat();
    // The char format for running text: top of the inline-format stack (or a
    // fresh one), always carrying the theme's text colour, not the widget palette.
    QTextCharFormat baseCharFormat() const;

    void createOverlayForCodeBlock(int blockId);
    void updateAllOverlaysGeometry();
    void toggleSection(int secId);
    void setupDocumentSettings();
    // Colours the document's default (unformatted) text with TextForeground
    // and keeps the widget palette's Text role in step. Called whenever the
    // colour palette changes.
    void applyDocumentTextColor();

    static QString languageFromInfoString(const markus::CodeBlock &code);
    static int getBlockQuoteMargin(int depth, int paragraphMargin);
    static int getDetailsBodyMargin(int depth);
    // Expand/collapse icon rendered at the start of a <details> header. Wraps
    // the glyph in a "details-toggle" anchor so it gets the hover tooltip and
    // a non-link colour; the glyph itself is drawn with the icon font.
    QString sectionIconHtml(int secId, bool isVisible) const;

    QPointF contentOffset() const;
    QRectF blockBoundingRect(const QTextBlock &block) const;
    QTextBlock blockForCodeId(int id) const;
    QPair<QString, QString> collectCodeById(int id) const;
    QMap<int, QRectF> collectBlockRects(int prop, int skipProp = -1) const;

    markus::StreamingBlockParser m_streamParser;
    markus::Options m_options;
    QByteArray m_buffer;
    QTextDocument *m_doc = nullptr;
    QTextCursor m_cursor;
    // Document position where the in-progress tail starts (-1 = none).
    // Kept as a plain position rather than a QTextCursor so that appending
    // text does not drag the boundary forward (which would defeat clearing).
    int m_tailStart = -1;

    QVector<ListState> m_listStack;
    QVector<TableState> m_tableStack;
    QStack<QTextCharFormat> m_textCharFormatStack;
    QMap<int, bool> m_toggleDetails;
    // Section id of the <details> block currently being rendered (0 = none).
    // beginBlock() tags every inner block with it so the section can be
    // toggled as a unit.
    int m_detailsSecId = 0;

    QHash<int, QFrame *> m_codeOverlays;
    int m_blockQuoteDepth = 0;
    // Indent level of a non-quote <details> body (tool output). paintEvent()
    // draws no quote line for it, so code blocks keep their syntax highlighting.
    int m_detailsBodyDepth = 0;
    // Level of the heading currently being rendered (0 = none). While non-zero,
    // inline markup (e.g. `code`) inherits the heading's font instead of the
    // inline-code "chip" styling.
    int m_headingLevel = 0;
    bool m_codeBlock = false;
    QString m_codeBlockLanguage;
    QChar m_codeFenceChar = QChar::Null;
    int m_nextDetailsId = 0;
    // Index of the <details> block within the in-progress tail being rendered
    // (-1 = not rendering the tail). Gives tail sections the stable ordinal
    // ids they will have once finalized.
    int m_tailDetailsIndex = -1;
    int m_nextCodeBlockId = 0;
    // True while renderPendingTail() re-renders the tail. Mermaid diagrams render
    // only for finalized blocks (expensive, and the tail changes on every feed).
    bool m_renderingTail = false;
    // SVG source for llamasvg:// image URLs, keyed by a hash of the content
    // (SVG blocks) or by the pending key (mermaid blocks, which get it as
    // soon as the async render finishes).
    QHash<QString, QByteArray> m_svgStore;
    // Persistent diagram cache (mermaid + math), keyed by mermaidDiagramKey()/
    // katexDiagramKey(). Survives reset() (unlike m_svgStore), so re-feeds keep it.
    QHash<QString, DiagramSvg> m_diagramCache;
    // Ordinal counter for pending mermaid diagram keys ("mmd-<n>").
    int m_nextMermaidKey = 0;
    int m_paragraphMargin = 0;
    bool m_skipNextParagraphBlock = false;
    bool m_expandDetailsByDefault = true;
    bool m_collapseToolCallsByDefault = true;
    double m_baseFontSize = 0.0;
    QFont m_baseFont;
    QFont m_monoFont;
    QHash<ColorRole, QColor> m_colorMap;
};
} // namespace LlamaCpp
