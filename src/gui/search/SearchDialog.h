#pragma once

#include "jmap/search/EmailSearch.h"

#include <QDialog>
#include <QString>

#include <string>
#include <vector>

class QLabel;
class QLineEdit;
class QListWidget;
class QPushButton;
class QToolButton;
class QWidget;

namespace javelin::gui::search
{

    struct SearchAccountChoice
    {
        std::string accountId;
        QString label;
    };

    struct SearchDialogOptions
    {
        std::vector<SearchAccountChoice> accounts;
        std::string selectedAccountId;
        javelin::jmap::search::EmailSearchCriteria criteria;
        // Editing an existing search tab: accepting replaces that tab's search unless the user
        // chooses to open the results in a new tab instead.
        bool editsExistingSearch = false;
    };

    class SearchDialog final : public QDialog
    {
        Q_OBJECT

      public:
        explicit SearchDialog(SearchDialogOptions options, QWidget* parent = nullptr);

        [[nodiscard]] javelin::jmap::search::EmailSearchCriteria criteria() const;
        [[nodiscard]] std::string accountId() const;
        [[nodiscard]] bool opensNewTab() const;
        [[nodiscard]] bool advancedFieldsVisible() const;

      protected:
        bool eventFilter(QObject* watched, QEvent* event) override;

      private:
        void setAdvancedFieldsVisible(bool visible);
        void selectAdjacentAccount(int direction);
        void updateAcceptability();
        void acceptInNewTab();
        [[nodiscard]] javelin::jmap::search::EmailSearchCriteria presentedCriteria() const;

        std::vector<SearchAccountChoice> m_accounts;
        // Refinements of the edited search the dialog does not present, such as quick filters or
        // a mailbox scope. They belong to that search's account and are dropped for another.
        javelin::jmap::search::EmailSearchCriteria m_criteria;
        std::string m_criteriaAccountId;
        QLineEdit* m_textEdit = nullptr;
        QListWidget* m_accountList = nullptr;
        QToolButton* m_advancedToggle = nullptr;
        QWidget* m_advancedFields = nullptr;
        QLineEdit* m_withEdit = nullptr;
        QLineEdit* m_fromEdit = nullptr;
        QLineEdit* m_toEdit = nullptr;
        QLineEdit* m_ccEdit = nullptr;
        QLineEdit* m_bccEdit = nullptr;
        QLineEdit* m_subjectEdit = nullptr;
        QLineEdit* m_bodyEdit = nullptr;
        QPushButton* m_searchButton = nullptr;
        QPushButton* m_newTabButton = nullptr;
        bool m_opensNewTab = false;
    };

} // namespace javelin::gui::search
