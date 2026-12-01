#include "gui/compose/ComposeBodyConverter.h"

#include <QStringList>
#include <QTextCharFormat>
#include <QTextCursor>
#include <QTextDocument>

#include <catch2/catch_test_macros.hpp>

#include <string>

TEST_CASE("Qt rich text is serialized as a clean HTML fragment", "[gui][compose]")
{
    QTextDocument document;
    document.setHtml(QStringLiteral(
        "<html><body style=\"font-family: System Font\"><p style=\"-qt-block-indent: 0\">"
        "<span style=\"font-weight:700; font-style:italic\">Hello</span></p></body></html>"));

    const auto html = javelin::gui::compose::cleanHtmlFromDocument(document);

    CHECK_FALSE(html.contains(QStringLiteral("<!DOCTYPE"), Qt::CaseInsensitive));
    CHECK_FALSE(html.contains(QStringLiteral("<html"), Qt::CaseInsensitive));
    CHECK_FALSE(html.contains(QStringLiteral("font-family"), Qt::CaseInsensitive));
    CHECK_FALSE(html.contains(QStringLiteral("-qt-"), Qt::CaseInsensitive));
    CHECK(html.contains(QStringLiteral("<strong><em>Hello</em></strong>")));
}

TEST_CASE("code formatting survives rich text sanitization", "[gui][compose]")
{
    QTextDocument document;
    document.setHtml(javelin::gui::compose::htmlForQtDocument(
        QStringLiteral("<p>Use <code>std::string</code> here.</p>")));

    const auto html = javelin::gui::compose::cleanHtmlFromDocument(document);

    CHECK(html.contains(QStringLiteral("<code>std::string</code>")));
    CHECK(javelin::gui::compose::plainTextFromHtml(
              QStringLiteral("<p>Use <code>std::string</code> here.</p>")) ==
          QStringLiteral("Use std::string here."));
}

TEST_CASE("Qt monospace formatting is serialized as a code tag", "[gui][compose]")
{
    QTextDocument document;
    document.setPlainText(QStringLiteral("std::string"));
    QTextCursor cursor{&document};
    cursor.select(QTextCursor::Document);
    QTextCharFormat format;
    format.setFontFamilies(QStringList{QStringLiteral("monospace")});
    cursor.mergeCharFormat(format);

    const auto html = javelin::gui::compose::cleanHtmlFromDocument(document);

    CHECK(html.contains(QStringLiteral("<code>std::string</code>")));
}

TEST_CASE("plain text lines become escaped HTML paragraphs", "[gui][compose]")
{
    const auto html =
        javelin::gui::compose::htmlFromPlainText(QStringLiteral("First & foremost\n\nLast <line>"));

    CHECK(html ==
          QStringLiteral("<p>First &amp; foremost</p>\n<p>&nbsp;</p>\n<p>Last &lt;line&gt;</p>"));
    CHECK(javelin::gui::compose::plainTextFromHtml(html).toStdString() ==
          std::string{"First & foremost\n\nLast <line>"});
}

TEST_CASE("deeply nested layout tables are flattened for the Qt document", "[gui][compose]")
{
    const auto html = javelin::gui::compose::htmlForQtDocument(QStringLiteral(
        "<table id=\"a\"><tr><td>one<table id=\"b\"><tr><td>two<table id=\"c\"><tr>"
        "<td>three<TABLE><tr><th>four</th></tr></TABLE></td></tr></table></td></tr></table>"
        "</td></tr></table>"));

    CHECK(html.count(QStringLiteral("<table"), Qt::CaseInsensitive) == 2);
    CHECK(html.count(QStringLiteral("</table"), Qt::CaseInsensitive) == 2);
    CHECK(html.contains(QStringLiteral("<table id=\"a\">")));
    CHECK(html.contains(QStringLiteral("<table id=\"b\">")));
    CHECK_FALSE(html.contains(QStringLiteral("id=\"c\"")));
    CHECK(html.contains(QStringLiteral("<div>three<div>four</div></div>")));
}

TEST_CASE("shallow tables are preserved for the Qt document", "[gui][compose]")
{
    const QString source = QStringLiteral("<table><tr><td>cell</td></tr></table>");
    CHECK(javelin::gui::compose::htmlForQtDocument(source) == source);
}

TEST_CASE("table tags with a quoted greater-than sign stay whole", "[gui][compose]")
{
    const auto html = javelin::gui::compose::htmlForQtDocument(QStringLiteral(
        "<table><tr><td><table><tr><td><table><tr><td title=\"a>b\">deep</td></tr></table>"
        "</td></tr></table></td></tr></table>"));

    CHECK_FALSE(html.contains(QStringLiteral("b\">")));
    CHECK(html.contains(QStringLiteral("<div>deep</div>")));
}

TEST_CASE("an unclosed inner table ends with its cell", "[gui][compose]")
{
    // The second inner table is left unclosed; the outer cell's end tag ends it, so the later
    // sibling table still sits at the second level and is preserved.
    const auto html = javelin::gui::compose::htmlForQtDocument(QStringLiteral(
        "<table id=\"outer\"><tr><td><table id=\"open\"><tr><td>left</td></tr></td>"
        "<td><table id=\"later\"><tr><td>right</td></tr></table></td></tr></table>"));

    CHECK(html.contains(QStringLiteral("<table id=\"later\">")));
    CHECK(html.count(QStringLiteral("<table"), Qt::CaseInsensitive) == 3);
    CHECK(html.count(QStringLiteral("</table"), Qt::CaseInsensitive) == 3);
    CHECK_FALSE(html.contains(QStringLiteral("<div>")));
}
