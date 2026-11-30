#pragma once

#include <QList>
#include <QString>
#include <optional>

namespace agentquestion {

struct Choice {
    QString key;
    QString label;
    bool operator==(const Choice&) const = default;
};

struct Question {
    QString text;
    QString detail;
    QList<Choice> choices;
    bool operator==(const Question&) const = default;
};

// Parses a permission or approval prompt with numbered choices from a pane's
// visible screen text. Conservative: returns std::nullopt unless the screen
// clearly shows a prompt above a contiguous 1, 2, ... choice block with one
// cursor-marked selection. `text` is the question line(s); `detail` is the
// associated context (command/description) when present, empty otherwise.
std::optional<Question> parse(const QString& visibleText);

} // namespace agentquestion
