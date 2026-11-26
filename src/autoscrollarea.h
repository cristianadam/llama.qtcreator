#pragma once

#include <QScrollArea>

class QScrollBar;

namespace LlamaCpp {

// A QScrollArea that pins the viewport to the bottom while content grows (a
// chat stream or tool output); following stops when the user scrolls up.
class AutoScrollArea : public QScrollArea
{
    Q_OBJECT

public:
    explicit AutoScrollArea(QWidget *parent = nullptr);

    // Snap the viewport to the very bottom and resume following.
    void followToBottom();

    // Whether the viewport is currently pinned to the bottom.
    bool following() const { return m_following; }

private:
    void maybeFollow();

    QScrollBar *m_scrollbar{nullptr};
    bool m_following{true};
    bool m_updating{false}; // guard while we move the scrollbar ourselves
    int m_max{-1};
};

} // namespace LlamaCpp
