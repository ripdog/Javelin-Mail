#include "gui/compose/ComposeBodyConverter.h"

#include <QRegularExpression>
#include <QStringList>
#include <QTextDocument>

#include <algorithm>
#include <optional>
#include <vector>

namespace javelin::gui::compose
{

    namespace
    {

        [[nodiscard]] QString semanticHtmlFromQtSpans(const QString& html)
        {
            static const QRegularExpression spanTag{QStringLiteral("<span\\b([^>]*)>|</span\\s*>"),
                                                    QRegularExpression::CaseInsensitiveOption};
            static const QRegularExpression styleAttribute{
                QStringLiteral("\\bstyle\\s*=\\s*([\"'])(.*?)\\1"),
                QRegularExpression::CaseInsensitiveOption};
            static const QRegularExpression boldStyle{
                QStringLiteral("\\bfont-weight\\s*:\\s*(?:bold|[6-9]00)"),
                QRegularExpression::CaseInsensitiveOption};
            static const QRegularExpression italicStyle{
                QStringLiteral("\\bfont-style\\s*:\\s*italic"),
                QRegularExpression::CaseInsensitiveOption};
            static const QRegularExpression underlineStyle{
                QStringLiteral("\\btext-decoration[^:]*:[^;]*\\bunderline\\b"),
                QRegularExpression::CaseInsensitiveOption};
            static const QRegularExpression strikeStyle{
                QStringLiteral("\\btext-decoration[^:]*:[^;]*\\bline-through\\b"),
                QRegularExpression::CaseInsensitiveOption};
            static const QRegularExpression codeStyle{
                QStringLiteral("\\bfont-family\\s*:\\s*(?:[\\\"']\\s*)?monospace\\b"),
                QRegularExpression::CaseInsensitiveOption};

            QString result;
            result.reserve(html.size());
            std::vector<QString> closingTags;
            qsizetype previousEnd = 0;
            auto matchIterator = spanTag.globalMatch(html);
            while (matchIterator.hasNext())
            {
                const auto match = matchIterator.next();
                result.append(html.sliced(previousEnd, match.capturedStart() - previousEnd));
                previousEnd = match.capturedEnd();

                if (match.capturedView().startsWith(QStringLiteral("</"), Qt::CaseInsensitive))
                {
                    if (!closingTags.empty())
                    {
                        result.append(closingTags.back());
                        closingTags.pop_back();
                    }
                    continue;
                }

                const auto styleMatch = styleAttribute.match(match.captured(1));
                const auto style = styleMatch.hasMatch() ? styleMatch.captured(2) : QString{};
                QString opening;
                QString closing;
                const auto appendTag = [&opening, &closing](const QString& name)
                {
                    opening.append(QStringLiteral("<%1>").arg(name));
                    closing.prepend(QStringLiteral("</%1>").arg(name));
                };
                if (boldStyle.match(style).hasMatch())
                {
                    appendTag(QStringLiteral("strong"));
                }
                if (italicStyle.match(style).hasMatch())
                {
                    appendTag(QStringLiteral("em"));
                }
                if (underlineStyle.match(style).hasMatch())
                {
                    appendTag(QStringLiteral("u"));
                }
                if (strikeStyle.match(style).hasMatch())
                {
                    appendTag(QStringLiteral("s"));
                }
                if (codeStyle.match(style).hasMatch())
                {
                    appendTag(QStringLiteral("code"));
                }
                result.append(opening);
                closingTags.push_back(closing);
            }
            result.append(html.sliced(previousEnd));
            while (!closingTags.empty())
            {
                result.append(closingTags.back());
                closingTags.pop_back();
            }
            return result;
        }

        // QTextDocument table layout cost grows steeply with nesting; marketing and ticketing
        // mail routinely nests layout tables a dozen levels deep, which stalls the editor for
        // tens of seconds. Tables nested beyond this depth are reduced to plain blocks.
        constexpr int maximumTableNesting = 2;

        struct OpenTableElement
        {
            bool table = false;
            bool flattened = false;
        };

        [[nodiscard]] QString flattenDeeplyNestedTables(const QString& html)
        {
            // A quoted attribute value may contain `>`. Only a quote that starts an attribute value
            // opens one, so the stray quotes of malformed markup do not swallow the document.
            static const QRegularExpression tableTag{
                QStringLiteral("<(/?)(table|thead|tbody|tfoot|tr|td|th|caption|colgroup|col)\\b"
                               "(?:=\\s*+\"[^\"]*+\"|=\\s*+'[^']*+'|[^>])*+>"),
                QRegularExpression::CaseInsensitiveOption};

            if (!html.contains(QStringLiteral("<table"), Qt::CaseInsensitive))
                return html;

            QString result;
            result.reserve(html.size());
            // Open tables and cells, innermost last. A cell's end tag also ends any table left
            // unclosed inside it, so one unclosed inner table does not nest every later table.
            std::vector<OpenTableElement> open;
            const auto innermostTableFlattened = [&open]
            {
                for (auto element = open.rbegin(); element != open.rend(); ++element)
                {
                    if (element->table)
                        return element->flattened;
                }
                return false;
            };
            const auto openTables = [&open]
            { return std::ranges::count_if(open, &OpenTableElement::table); };
            const auto closeImplicitly = [&result](const OpenTableElement& element)
            {
                if (element.table && !element.flattened)
                    result.append(QStringLiteral("</table>"));
                else if (!element.table && element.flattened)
                    result.append(QStringLiteral("</div>"));
            };
            const auto closeOpenCell = [&open, &closeImplicitly]
            {
                if (!open.empty() && !open.back().table)
                {
                    closeImplicitly(open.back());
                    open.pop_back();
                }
            };
            // Pops through the innermost element of the given kind, closing the elements left
            // open inside it. Returns the matched element, or nothing when none is open.
            const auto closeThrough = [&open, &closeImplicitly](const bool table)
            {
                const auto match =
                    std::ranges::find(open.rbegin(), open.rend(), table, &OpenTableElement::table);
                if (match == open.rend())
                    return std::optional<OpenTableElement>{};
                const auto matched = *match;
                const auto first = match.base() - 1;
                for (auto element = open.end() - 1; element != first; --element)
                    closeImplicitly(*element);
                open.erase(first, open.end());
                return std::optional{matched};
            };

            qsizetype previousEnd = 0;
            auto matches = tableTag.globalMatch(html);
            while (matches.hasNext())
            {
                const auto match = matches.next();
                result.append(html.sliced(previousEnd, match.capturedStart() - previousEnd));
                previousEnd = match.capturedEnd();

                const bool closing = !match.capturedView(1).isEmpty();
                const auto name = match.captured(2).toLower();
                if (name == QStringLiteral("table"))
                {
                    if (closing)
                    {
                        const auto table = closeThrough(true);
                        if (!table.has_value() || !table->flattened)
                            result.append(match.capturedView());
                    }
                    else
                    {
                        const bool flattened = openTables() >= maximumTableNesting;
                        open.push_back({.table = true, .flattened = flattened});
                        if (!flattened)
                            result.append(match.capturedView());
                    }
                    continue;
                }

                const bool cell = name == QStringLiteral("td") || name == QStringLiteral("th") ||
                                  name == QStringLiteral("caption");
                if (cell && closing)
                {
                    const auto element = closeThrough(false);
                    const bool flattened =
                        element.has_value() ? element->flattened : innermostTableFlattened();
                    if (flattened)
                        result.append(QStringLiteral("</div>"));
                    else
                        result.append(match.capturedView());
                    continue;
                }

                // Any other table structure tag ends a cell whose end tag was omitted.
                closeOpenCell();
                const bool flattened = innermostTableFlattened();
                if (cell)
                {
                    open.push_back({.table = false, .flattened = flattened});
                    if (flattened)
                        result.append(QStringLiteral("<div>"));
                    else
                        result.append(match.capturedView());
                    continue;
                }
                if (!flattened)
                    result.append(match.capturedView());
            }
            result.append(html.sliced(previousEnd));
            while (!open.empty())
            {
                closeImplicitly(open.back());
                open.pop_back();
            }
            return result;
        }

    } // namespace

    QString htmlForQtDocument(QString html)
    {
        static const QRegularExpression codeOpenTag{QStringLiteral("<code\\b[^>]*>"),
                                                    QRegularExpression::CaseInsensitiveOption};
        static const QRegularExpression codeCloseTag{QStringLiteral("</code\\s*>"),
                                                     QRegularExpression::CaseInsensitiveOption};

        html.replace(codeOpenTag, QStringLiteral("<span style=\"font-family: monospace;\">"));
        html.replace(codeCloseTag, QStringLiteral("</span>"));
        return flattenDeeplyNestedTables(html);
    }

    QString cleanHtmlFromDocument(const QTextDocument& document)
    {
        static const QRegularExpression body{QStringLiteral("<body\\b[^>]*>(.*)</body\\s*>"),
                                             QRegularExpression::CaseInsensitiveOption |
                                                 QRegularExpression::DotMatchesEverythingOption};
        static const QRegularExpression generatedAttribute{
            QStringLiteral("\\s(?:style|class)\\s*=\\s*(\"[^\"]*\"|'[^']*')"),
            QRegularExpression::CaseInsensitiveOption};
        static const QRegularExpression qtAttribute{
            QStringLiteral("\\s-qt-[a-z-]+\\s*=\\s*(\"[^\"]*\"|'[^']*')"),
            QRegularExpression::CaseInsensitiveOption};

        const auto generated = document.toHtml();
        const auto bodyMatch = body.match(generated);
        auto content = bodyMatch.hasMatch() ? bodyMatch.captured(1) : generated;
        content = semanticHtmlFromQtSpans(content);
        content.remove(generatedAttribute);
        content.remove(qtAttribute);
        content.replace(QStringLiteral("<br />"), QStringLiteral("<br>"));
        content.replace(QStringLiteral("<hr />"), QStringLiteral("<hr>"));
        return content.trimmed();
    }

    QString htmlFromPlainText(const QString& plainText)
    {
        QStringList paragraphs;
        const auto lines = plainText.split(QLatin1Char('\n'), Qt::KeepEmptyParts);
        paragraphs.reserve(lines.size());
        for (const auto& line : lines)
        {
            paragraphs.push_back(line.isEmpty()
                                     ? QStringLiteral("<p>&nbsp;</p>")
                                     : QStringLiteral("<p>%1</p>").arg(line.toHtmlEscaped()));
        }
        return paragraphs.join(QLatin1Char('\n'));
    }

    QString plainTextFromHtml(const QString& html)
    {
        QTextDocument document;
        document.setHtml(htmlForQtDocument(html));
        auto lines = document.toPlainText().split(QLatin1Char('\n'), Qt::KeepEmptyParts);
        for (auto& line : lines)
        {
            if (line.trimmed().isEmpty())
            {
                line.clear();
            }
        }
        return lines.join(QLatin1Char('\n'));
    }

} // namespace javelin::gui::compose
