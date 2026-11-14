#include "gui/search/SearchDialog.h"
#include "gui/widgets/EmailAddressLineEdit.h"

#include <KLocalizedString>

#include <QDialogButtonBox>
#include <QFormLayout>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QPushButton>
#include <QToolButton>
#include <QVBoxLayout>

#include <algorithm>
#include <array>
#include <optional>
#include <string>
#include <utility>

namespace javelin::gui::search
{
    namespace
    {
        constexpr int maximumVisibleAccountRows = 6;

        [[nodiscard]] std::optional<std::string> optionalText(const QLineEdit& edit)
        {
            const auto value = edit.text().trimmed();
            return value.isEmpty() ? std::optional<std::string>{std::nullopt}
                                   : std::optional<std::string>{value.toStdString()};
        }

        void setOptionalText(QLineEdit& edit, const std::optional<std::string>& value)
        {
            edit.setText(value.has_value() ? QString::fromStdString(*value) : QString{});
        }

        [[nodiscard]] bool hasAdvancedCriteria(const javelin::jmap::search::EmailSearchCriteria& c)
        {
            return c.with.has_value() || c.from.has_value() || c.to.has_value() ||
                   c.cc.has_value() || c.bcc.has_value() || c.subject.has_value() ||
                   c.body.has_value();
        }
    } // namespace

    SearchDialog::SearchDialog(SearchDialogOptions options, QWidget* parent)
        : QDialog(parent), m_accounts(std::move(options.accounts)),
          m_criteria(std::move(options.criteria)), m_criteriaAccountId(options.selectedAccountId)
    {
        setWindowTitle(i18nc("@title:window", "Search"));

        m_textEdit = new QLineEdit(this);
        m_textEdit->setPlaceholderText(i18nc("@info:placeholder", "Search mail"));
        m_textEdit->setClearButtonEnabled(true);
        m_textEdit->setAccessibleName(i18nc("@label email search field", "Search text"));

        auto* accountLabel = new QLabel(i18nc("@label search account list", "Account:"), this);
        m_accountList = new QListWidget(this);
        m_accountList->setFocusPolicy(Qt::NoFocus);
        m_accountList->setSelectionMode(QAbstractItemView::SingleSelection);
        m_accountList->setAccessibleName(i18nc("@label search account list", "Account"));
        accountLabel->setBuddy(m_accountList);
        int selectedRow = 0;
        for (std::size_t index = 0; index < m_accounts.size(); ++index)
        {
            m_accountList->addItem(m_accounts[index].label);
            if (m_accounts[index].accountId == options.selectedAccountId)
                selectedRow = static_cast<int>(index);
        }
        if (!m_accounts.empty())
            m_accountList->setCurrentRow(selectedRow);
        const int visibleRows =
            std::clamp(static_cast<int>(m_accounts.size()), 1, maximumVisibleAccountRows);
        m_accountList->setFixedHeight(m_accountList->sizeHintForRow(0) * visibleRows +
                                      2 * m_accountList->frameWidth());
        m_accountList->setToolTip(i18nc("@info:tooltip", "Press Up or Down to change the account"));
        const bool accountChoiceVisible = m_accounts.size() > 1;
        accountLabel->setVisible(accountChoiceVisible);
        m_accountList->setVisible(accountChoiceVisible);

        m_advancedToggle = new QToolButton(this);
        m_advancedToggle->setText(i18nc("@action:button show more search fields", "Advanced"));
        m_advancedToggle->setCheckable(true);
        m_advancedToggle->setAutoRaise(true);
        m_advancedToggle->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);

        m_withEdit = new widgets::EmailAddressLineEdit(true, this);
        m_fromEdit = new widgets::EmailAddressLineEdit(false, this);
        m_toEdit = new widgets::EmailAddressLineEdit(true, this);
        m_ccEdit = new widgets::EmailAddressLineEdit(true, this);
        m_bccEdit = new widgets::EmailAddressLineEdit(true, this);
        m_subjectEdit = new QLineEdit(this);
        m_bodyEdit = new QLineEdit(this);

        m_advancedFields = new QWidget(this);
        auto* advancedLayout = new QFormLayout(m_advancedFields);
        advancedLayout->setContentsMargins(0, 0, 0, 0);
        advancedLayout->addRow(i18nc("@label email search participant", "With:"), m_withEdit);
        advancedLayout->addRow(i18nc("@label email sender search field", "From:"), m_fromEdit);
        advancedLayout->addRow(i18nc("@label email recipient search field", "To:"), m_toEdit);
        advancedLayout->addRow(i18nc("@label email carbon-copy search field", "Cc:"), m_ccEdit);
        advancedLayout->addRow(i18nc("@label email blind-carbon-copy search field", "Bcc:"),
                               m_bccEdit);
        advancedLayout->addRow(i18nc("@label email subject search field", "Subject:"),
                               m_subjectEdit);
        advancedLayout->addRow(i18nc("@label email body search field", "Body:"), m_bodyEdit);

        auto* buttons = new QDialogButtonBox(QDialogButtonBox::Cancel, this);
        m_searchButton =
            buttons->addButton(i18nc("@action:button", "Search"), QDialogButtonBox::AcceptRole);
        m_searchButton->setDefault(true);
        m_newTabButton = buttons->addButton(i18nc("@action:button", "Search in New Tab"),
                                            QDialogButtonBox::ActionRole);
        m_newTabButton->setToolTip(i18nc("@info:tooltip", "Alt+Enter"));
        m_newTabButton->setVisible(options.editsExistingSearch);
        connect(buttons, &QDialogButtonBox::accepted, this, &QDialog::accept);
        connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
        connect(m_newTabButton, &QPushButton::clicked, this, &SearchDialog::acceptInNewTab);
        connect(m_advancedToggle, &QToolButton::toggled, this,
                &SearchDialog::setAdvancedFieldsVisible);

        auto* layout = new QVBoxLayout(this);
        layout->addWidget(m_textEdit);
        layout->addWidget(accountLabel);
        layout->addWidget(m_accountList);
        layout->addWidget(m_advancedToggle, 0, Qt::AlignLeft);
        layout->addWidget(m_advancedFields);
        layout->addStretch(1);
        layout->addWidget(buttons);

        const std::array<QLineEdit*, 8> edits{m_textEdit, m_withEdit, m_fromEdit,    m_toEdit,
                                              m_ccEdit,   m_bccEdit,  m_subjectEdit, m_bodyEdit};
        for (auto* edit : edits)
        {
            edit->installEventFilter(this);
            connect(edit, &QLineEdit::textChanged, this, &SearchDialog::updateAcceptability);
        }

        m_textEdit->setText(m_criteria.text.has_value() ? QString::fromStdString(*m_criteria.text)
                                                        : QString{});
        setOptionalText(*m_withEdit, m_criteria.with);
        setOptionalText(*m_fromEdit, m_criteria.from);
        setOptionalText(*m_toEdit, m_criteria.to);
        setOptionalText(*m_ccEdit, m_criteria.cc);
        setOptionalText(*m_bccEdit, m_criteria.bcc);
        setOptionalText(*m_subjectEdit, m_criteria.subject);
        setOptionalText(*m_bodyEdit, m_criteria.body);
        m_textEdit->selectAll();
        m_textEdit->setFocus(Qt::OtherFocusReason);

        const bool showAdvanced = hasAdvancedCriteria(m_criteria);
        m_advancedToggle->setChecked(showAdvanced);
        setAdvancedFieldsVisible(showAdvanced);
        updateAcceptability();
    }

    javelin::jmap::search::EmailSearchCriteria SearchDialog::criteria() const
    {
        if (accountId() != m_criteriaAccountId)
            return presentedCriteria();
        auto result = m_criteria;
        const auto presented = presentedCriteria();
        result.text = presented.text;
        result.with = presented.with;
        result.from = presented.from;
        result.to = presented.to;
        result.cc = presented.cc;
        result.bcc = presented.bcc;
        result.subject = presented.subject;
        result.body = presented.body;
        return result;
    }

    javelin::jmap::search::EmailSearchCriteria SearchDialog::presentedCriteria() const
    {
        javelin::jmap::search::EmailSearchCriteria result;
        result.text = optionalText(*m_textEdit);
        result.with = optionalText(*m_withEdit);
        result.from = optionalText(*m_fromEdit);
        result.to = optionalText(*m_toEdit);
        result.cc = optionalText(*m_ccEdit);
        result.bcc = optionalText(*m_bccEdit);
        result.subject = optionalText(*m_subjectEdit);
        result.body = optionalText(*m_bodyEdit);
        return result;
    }

    std::string SearchDialog::accountId() const
    {
        const int row = m_accountList->currentRow();
        if (row < 0 || static_cast<std::size_t>(row) >= m_accounts.size())
            return {};
        return m_accounts[static_cast<std::size_t>(row)].accountId;
    }

    bool SearchDialog::opensNewTab() const
    {
        return m_opensNewTab;
    }

    bool SearchDialog::advancedFieldsVisible() const
    {
        return !m_advancedFields->isHidden();
    }

    bool SearchDialog::eventFilter(QObject* watched, QEvent* event)
    {
        if (event->type() != QEvent::KeyPress)
            return QDialog::eventFilter(watched, event);

        const auto* keyEvent = static_cast<QKeyEvent*>(event);
        const bool addressEdit = qobject_cast<widgets::EmailAddressLineEdit*>(watched) != nullptr;
        const auto key = keyEvent->key();
        if ((key == Qt::Key_Return || key == Qt::Key_Enter) &&
            keyEvent->modifiers().testFlag(Qt::AltModifier) && !m_newTabButton->isHidden())
        {
            if (m_newTabButton->isEnabled())
                acceptInNewTab();
            return true;
        }
        // Address fields use Up and Down for their completion popups.
        if (!addressEdit && keyEvent->modifiers() == Qt::NoModifier &&
            (key == Qt::Key_Up || key == Qt::Key_Down))
        {
            selectAdjacentAccount(key == Qt::Key_Up ? -1 : 1);
            return true;
        }
        return QDialog::eventFilter(watched, event);
    }

    void SearchDialog::setAdvancedFieldsVisible(const bool visible)
    {
        m_advancedToggle->setArrowType(visible ? Qt::DownArrow : Qt::RightArrow);
        m_advancedFields->setVisible(visible);
        adjustSize();
        resize(std::max(width(), 460), sizeHint().height());
    }

    void SearchDialog::selectAdjacentAccount(const int direction)
    {
        const int count = m_accountList->count();
        if (count < 2)
            return;
        const int current = std::max(m_accountList->currentRow(), 0);
        m_accountList->setCurrentRow((current + direction + count) % count);
    }

    void SearchDialog::updateAcceptability()
    {
        // Refinements alone are not a search; the user must enter something the dialog shows.
        const bool acceptable =
            !javelin::jmap::search::isEmpty(presentedCriteria()) && !accountId().empty();
        m_searchButton->setEnabled(acceptable);
        m_newTabButton->setEnabled(acceptable);
    }

    void SearchDialog::acceptInNewTab()
    {
        m_opensNewTab = true;
        accept();
    }

} // namespace javelin::gui::search
