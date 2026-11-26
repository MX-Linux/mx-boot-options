/** SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once

#include <QString>

// Decode shell quoting on one assignment word without evaluating substitutions.
[[nodiscard]] inline QString grubValue(const QString &assignment) {
    const QString word = assignment.section('=', 1);
    QString value;
    QChar quote;
    for (qsizetype i = 0; i < word.size(); ++i) {
        const QChar c = word.at(i);
        if (quote.isNull() && c.isSpace()) {
            break;
        }
        if (quote.isNull() && (c == '\'' || c == '"')) {
            quote = c;
        } else if (c == quote) {
            quote = {};
        } else if (c == '\\' && quote != '\'' && i + 1 < word.size()
                   && (quote.isNull() || QStringLiteral("\\\"$`").contains(word.at(i + 1)))) {
            value += word.at(++i);
        } else {
            value += c;
        }
    }
    return value;
}

[[nodiscard]] inline QString quotedGrubValue(QString value) {
    value.replace('\\', "\\\\");
    value.replace('"', "\\\"");
    value.replace('$', "\\$");
    value.replace('`', "\\`");
    return '"' + value + '"';
}
