#include "gui/search/SearchDialog.h"

#include <QAbstractButton>
#include <QApplication>
#include <QKeyEvent>
#include <QLineEdit>
#include <QListWidget>
#include <QPushButton>
#include <QToolButton>

#include <catch2/catch_test_macros.hpp>

namespace
{
    [[nodiscard]] javelin::gui::search::SearchDialogOptions
    options(javelin::jmap::search::EmailSearchCriteria criteria = {},
            const bool editsExistingSearch = false)
    {
        return {
            .accounts = {{.accountId = "personal", .label = QStringLiteral("Personal")},
                         {.accountId = "work", .label = QStringLiteral("Work")},
                         {.accountId = "lists", .label = QStringLiteral("Lists")}},
            .selectedAccountId = "work",
            .criteria = std::move(criteria),
            .editsExistingSearch = editsExistingSearch,
        };
    }

    void pressKey(QWidget& target, const int key,
                  const Qt::KeyboardModifiers modifiers = Qt::NoModifier)
    {
        QKeyEvent press{QEvent::KeyPress, key, modifiers};
        QApplication::sendEvent(&target, &press);
        QKeyEvent release{QEvent::KeyRelease, key, modifiers};
        QApplication::sendEvent(&target, &release);
    }

    [[nodiscard]] QPushButton* buttonWithText(QWidget& parent, const QString& text)
    {
        for (auto* button : parent.findChildren<QPushButton*>())
        {
            if (button->text() == text)
                return button;
        }
        return nullptr;
    }

    [[nodiscard]] QLineEdit& primaryEdit(QWidget& dialog)
    {
        auto* edit = dialog.findChild<QLineEdit*>();
        REQUIRE(edit != nullptr);
        return *edit;
    }
} // namespace

TEST_CASE("search dialog starts compact on the preferred account", "[gui][search]")
{
    javelin::gui::search::SearchDialog dialog{options()};

    CHECK_FALSE(dialog.advancedFieldsVisible());
    CHECK(dialog.accountId() == "work");
    auto* search = buttonWithText(dialog, QStringLiteral("Search"));
    REQUIRE(search != nullptr);
    CHECK_FALSE(search->isEnabled());
    auto* newTab = buttonWithText(dialog, QStringLiteral("Search in New Tab"));
    REQUIRE(newTab != nullptr);
    CHECK(newTab->isHidden());

    primaryEdit(dialog).setText(QStringLiteral("invoice"));
    CHECK(search->isEnabled());
    CHECK(dialog.criteria().text == std::optional<std::string>{"invoice"});
}

TEST_CASE("search dialog switches accounts with Up and Down", "[gui][search]")
{
    javelin::gui::search::SearchDialog dialog{options()};
    auto& edit = primaryEdit(dialog);

    pressKey(edit, Qt::Key_Down);
    CHECK(dialog.accountId() == "lists");
    pressKey(edit, Qt::Key_Down);
    CHECK(dialog.accountId() == "personal");
    pressKey(edit, Qt::Key_Up);
    CHECK(dialog.accountId() == "lists");
}

TEST_CASE("search dialog reveals advanced fields only when they are in use", "[gui][search]")
{
    javelin::gui::search::SearchDialog dialog{
        options({.text = std::nullopt, .from = "alice@example.com"}, true)};

    CHECK(dialog.advancedFieldsVisible());
    CHECK(dialog.criteria().from == std::optional<std::string>{"alice@example.com"});
    auto* toggle = dialog.findChild<QToolButton*>();
    REQUIRE(toggle != nullptr);
    CHECK(toggle->isChecked());
    toggle->setChecked(false);
    CHECK_FALSE(dialog.advancedFieldsVisible());
    CHECK(dialog.criteria().from == std::optional<std::string>{"alice@example.com"});
}

TEST_CASE("editing a search can open the revised search in a new tab", "[gui][search]")
{
    javelin::gui::search::SearchDialog dialog{options({.text = "invoice"}, true)};
    auto* newTab = buttonWithText(dialog, QStringLiteral("Search in New Tab"));
    REQUIRE(newTab != nullptr);
    CHECK_FALSE(newTab->isHidden());
    CHECK_FALSE(dialog.opensNewTab());

    pressKey(primaryEdit(dialog), Qt::Key_Return, Qt::AltModifier);
    CHECK(dialog.result() == QDialog::Accepted);
    CHECK(dialog.opensNewTab());
}

TEST_CASE("search dialog keeps criteria it does not present", "[gui][search]")
{
    javelin::gui::search::SearchDialog dialog{
        options({.text = "invoice", .inMailbox = "inbox", .unreadOnly = true}, true)};

    primaryEdit(dialog).setText(QStringLiteral("receipt"));
    const auto criteria = dialog.criteria();
    CHECK(criteria.text == std::optional<std::string>{"receipt"});
    CHECK(criteria.inMailbox == std::optional<std::string>{"inbox"});
    CHECK(criteria.unreadOnly);
}

TEST_CASE("search dialog drops hidden refinements for another account", "[gui][search]")
{
    javelin::gui::search::SearchDialog dialog{options(
        {.text = "invoice", .inMailbox = "inbox", .unreadOnly = true, .tags = {"$work"}}, true)};

    pressKey(primaryEdit(dialog), Qt::Key_Down);
    REQUIRE(dialog.accountId() == "lists");
    auto criteria = dialog.criteria();
    CHECK(criteria.text == std::optional<std::string>{"invoice"});
    CHECK_FALSE(criteria.inMailbox.has_value());
    CHECK_FALSE(criteria.unreadOnly);
    CHECK(criteria.tags.empty());

    pressKey(primaryEdit(dialog), Qt::Key_Up);
    REQUIRE(dialog.accountId() == "work");
    criteria = dialog.criteria();
    CHECK(criteria.inMailbox == std::optional<std::string>{"inbox"});
    CHECK(criteria.unreadOnly);
}

TEST_CASE("search dialog does not search on hidden refinements alone", "[gui][search]")
{
    javelin::gui::search::SearchDialog dialog{
        options({.text = "invoice", .unreadOnly = true, .quickText = "acme"}, true)};
    auto* search = buttonWithText(dialog, QStringLiteral("Search"));
    REQUIRE(search != nullptr);
    CHECK(search->isEnabled());

    primaryEdit(dialog).clear();
    CHECK_FALSE(search->isEnabled());
    pressKey(primaryEdit(dialog), Qt::Key_Return);
    CHECK(dialog.result() != QDialog::Accepted);
}
