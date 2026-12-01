#include "gui/calendar/MonthCalendarWidget.h"
#include "gui/accessibility/AccessibleFactory.h"
#include "gui/calendar/CalendarDefaultNotificationsDialog.h"
#include "gui/calendar/CalendarEventButton.h"
#include "gui/calendar/CalendarPresentation.h"
#include "gui/calendar/CalendarTimeGrid.h"
#include "gui/calendar/MonthCalendarLayout.h"

#include <KDatePicker>
#include <KLocalizedString>

#include <QAccessible>
#include <QAccessibleWidget>
#include <QActionGroup>
#include <QApplication>
#include <QColorDialog>
#include <QDialog>
#include <QDialogButtonBox>
#include <QEvent>
#include <QFocusEvent>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QInputDialog>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMenu>
#include <QMessageBox>
#include <QMouseEvent>
#include <QPixmap>
#include <QPushButton>
#include <QResizeEvent>
#include <QTimer>
#include <QToolButton>
#include <QVBoxLayout>

#include <algorithm>
#include <functional>
#include <unordered_map>

namespace javelin::gui::calendar
{
    namespace
    {
        [[nodiscard]] QIcon colorSwatch(const QColor& color)
        {
            QPixmap swatch{12, 12};
            swatch.fill(color);
            return QIcon{swatch};
        }

        QDate eventLastDate(const MonthEvent& event)
        {
            return monthEventLastDate(event.start, event.end);
        }

    } // namespace

    class MonthCalendarGridWidget final : public QWidget
    {
      public:
        explicit MonthCalendarGridWidget(QWidget* parent = nullptr) : QWidget(parent)
        {
            setObjectName(QStringLiteral("calendarGrid"));
        }
    };

    class DayCellWidget final : public QWidget
    {
        struct RenderedEvent
        {
            std::string accountId;
            std::string eventId;
            std::optional<std::string> recurrenceId;
            CalendarEventButton* button = nullptr;

            [[nodiscard]] bool matches(const MonthEvent& event) const
            {
                return accountId == event.accountId && eventId == event.eventId &&
                       recurrenceId == event.recurrenceId;
            }
        };

      public:
        explicit DayCellWidget(const int gridIndex, QWidget* parent = nullptr)
            : QWidget(parent), m_gridIndex(gridIndex)
        {
            setMinimumSize(90, 76);
            setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Expanding);
            setObjectName(QStringLiteral("calendarDayCell"));
            m_layout = new QVBoxLayout(this);
            m_layout->setContentsMargins(4, 3, 4, 3);
            m_layout->setSpacing(2);
            m_day = new QLabel(this);
            m_layout->addWidget(m_day);
            m_layout->addStretch();
        }

        void setDate(const QDate& date, const bool adjacent, const bool selected,
                     const QLocale& locale)
        {
            m_date = date;
            m_selected = selected;
            m_today = date == QDate::currentDate();
            const auto weekday = locale.dayName(date.dayOfWeek(), QLocale::LongFormat);
            m_accessibleDateLabel = adjacent
                                        ? i18nc("@item accessible adjacent-month calendar date",
                                                "%1 %2 %3", weekday, QString::number(date.day()),
                                                locale.monthName(date.month(), QLocale::LongFormat))
                                        : i18nc("@item accessible calendar date", "%1 %2", weekday,
                                                QString::number(date.day()));
            m_day->setText(QString::number(date.day()));
            const auto border = m_today ? QStringLiteral("2px solid palette(highlight)")
                                        : QStringLiteral("1px solid palette(mid)");
            const auto background = selected ? QStringLiteral("palette(alternate-base)")
                                             : QStringLiteral("palette(base)");
            const auto text = adjacent
                                  ? palette().color(QPalette::Active, QPalette::PlaceholderText)
                                  : palette().color(QPalette::Active, QPalette::Text);
            auto dayPalette = m_day->palette();
            dayPalette.setColor(QPalette::WindowText, text);
            m_day->setPalette(dayPalette);
            setStyleSheet(QStringLiteral("#calendarDayCell { border: %1; background: %2; }")
                              .arg(border, background));
        }

        void setEventCount(const int count)
        {
            if (m_eventCount == count)
                return;
            m_eventCount = count;
            if (QAccessible::isActive())
            {
                QAccessibleEvent event{this, QAccessible::NameChanged};
                QAccessible::updateAccessibility(&event);
            }
        }

        void updateEvents(const std::vector<const MonthEvent*>& events, const std::size_t visible)
        {
            setEventCount(static_cast<int>(events.size()));

            std::vector<RenderedEvent> next;
            next.reserve(visible);
            for (std::size_t index = 0; index < visible; ++index)
            {
                const auto& event = *events[index];
                const auto found =
                    std::ranges::find_if(m_renderedEvents, [&event](const RenderedEvent& rendered)
                                         { return rendered.matches(event); });

                RenderedEvent rendered;
                if (found != m_renderedEvents.end())
                {
                    rendered = std::move(*found);
                    m_renderedEvents.erase(found);
                }
                else
                {
                    rendered = RenderedEvent{
                        .accountId = event.accountId,
                        .eventId = event.eventId,
                        .recurrenceId = event.recurrenceId,
                        .button = new CalendarEventButton(this),
                    };
                    auto* button = rendered.button;
                    QObject::connect(
                        button, &QToolButton::clicked, button,
                        [this, button]
                        {
                            const auto current =
                                std::ranges::find(m_renderedEvents, button, &RenderedEvent::button);
                            if (current != m_renderedEvents.end() && eventActivated)
                                eventActivated(m_date, current->accountId, current->eventId,
                                               current->recurrenceId);
                        });
                    QObject::connect(
                        button, &CalendarEventButton::contextMenuRequested, button,
                        [this, button](const QPoint& globalPosition)
                        {
                            const auto current =
                                std::ranges::find(m_renderedEvents, button, &RenderedEvent::button);
                            if (current != m_renderedEvents.end() && eventContextMenuRequested)
                                eventContextMenuRequested(globalPosition, current->accountId,
                                                          current->eventId, current->recurrenceId);
                        });
                }

                rendered.button->setCalendarEventPresentation(
                    event.title, event.start, event.end, event.allDay, event.recurring, m_date,
                    monthEventAccessibleName(event, m_date), event.color);
                rendered.button->setToolTip(event.title);
                m_layout->insertWidget(1 + static_cast<int>(index), rendered.button);
                next.push_back(std::move(rendered));
            }

            for (const auto& stale : m_renderedEvents)
                delete stale.button;
            m_renderedEvents = std::move(next);

            const auto overflow = static_cast<int>(events.size() - visible);
            if (overflow <= 0)
            {
                delete m_overflowButton;
                m_overflowButton = nullptr;
                m_overflow = 0;
                return;
            }

            m_overflow = overflow;
            if (m_overflowButton == nullptr)
            {
                m_overflowButton = new QToolButton(this);
                m_overflowButton->setAutoRaise(true);
                QObject::connect(m_overflowButton, &QToolButton::clicked, m_overflowButton,
                                 [this]
                                 {
                                     if (overflowActivated)
                                         overflowActivated(m_date);
                                 });
            }
            m_overflowButton->setText(
                i18nc("@action:button additional calendar events", "+%1 more", overflow));
            m_overflowButton->setAccessibleName(
                i18ncp("@action:button accessible additional calendar events", "Show %1 more event",
                       "Show %1 more events", overflow));
            m_layout->insertWidget(m_layout->count() - 1, m_overflowButton);
        }

        [[nodiscard]] QString accessibleName() const
        {
            QStringList parts{m_accessibleDateLabel};
            if (m_today)
                parts.push_back(i18nc("@info accessible calendar date state", "Today"));
            if (m_eventCount > 0)
                parts.push_back(i18np("%1 event", "%1 events", m_eventCount));
            return parts.join(QStringLiteral(", "));
        }

        [[nodiscard]] QDate date() const
        {
            return m_date;
        }

        [[nodiscard]] int gridIndex() const
        {
            return m_gridIndex;
        }

        [[nodiscard]] bool selected() const
        {
            return m_selected;
        }

        [[nodiscard]] int overflow() const
        {
            return m_overflow;
        }

        [[nodiscard]] std::size_t visibleEventCount(const std::size_t eventCount) const
        {
            const auto margins = m_layout->contentsMargins();
            return monthCellVisibleEventCount(
                height(), m_day->sizeHint().height(), fontMetrics().height() + 6,
                margins.top() + margins.bottom(), m_layout->spacing(), eventCount);
        }
        std::function<void(const QDate&)> clicked;
        std::function<void(const QDate&, const std::string&, const std::string&,
                           const std::optional<std::string>&)>
            eventActivated;
        std::function<void(const QPoint&, const std::string&, const std::string&,
                           const std::optional<std::string>&)>
            eventContextMenuRequested;
        std::function<void(const QDate&)> overflowActivated;

      protected:
        void mousePressEvent(QMouseEvent* event) override
        {
            if (event->button() == Qt::LeftButton && clicked)
                clicked(m_date);
            QWidget::mousePressEvent(event);
        }

      private:
        QDate m_date;
        QString m_accessibleDateLabel;
        QLabel* m_day = nullptr;
        QVBoxLayout* m_layout = nullptr;
        std::vector<RenderedEvent> m_renderedEvents;
        QToolButton* m_overflowButton = nullptr;
        int m_gridIndex = 0;
        int m_eventCount = 0;
        int m_overflow = 0;
        bool m_selected = false;
        bool m_today = false;
    };

    namespace
    {
        [[nodiscard]] QList<QToolButton*> directEventButtons(const DayCellWidget* cell)
        {
            QList<QToolButton*> result;
            const auto* layout = cell->layout();
            if (layout == nullptr)
                return result;
            for (int index = 0; index < layout->count(); ++index)
            {
                auto* item = layout->itemAt(index);
                if (item == nullptr)
                    continue;
                if (auto* button = qobject_cast<QToolButton*>(item->widget()); button != nullptr)
                    result.push_back(button);
            }
            return result;
        }

        class AccessibleCalendarHeader final : public QAccessibleWidget
        {
          public:
            explicit AccessibleCalendarHeader(QLabel* label)
                : QAccessibleWidget(label, QAccessible::ColumnHeader)
            {
            }
        };
    } // namespace

    class AccessibleMonthCalendar final : public QAccessibleWidget
    {
      public:
        explicit AccessibleMonthCalendar(MonthCalendarWidget* calendar)
            : QAccessibleWidget(calendar, QAccessible::Pane)
        {
        }

        [[nodiscard]] QString text(const QAccessible::Text type) const override
        {
            if (type == QAccessible::Name)
            {
                auto* calendar = qobject_cast<MonthCalendarWidget*>(object());
                return calendar != nullptr ? calendar->m_title->text() : QString{};
            }
            return QAccessibleWidget::text(type);
        }
    };

    class AccessibleMonthCalendarGrid final : public QAccessibleWidget,
                                              public QAccessibleTableInterface,
                                              public QAccessibleSelectionInterface
    {
      public:
        explicit AccessibleMonthCalendarGrid(MonthCalendarGridWidget* grid)
            : QAccessibleWidget(grid, QAccessible::Table)
        {
        }

        [[nodiscard]] QAccessibleInterface* childAt(const int x, const int y) const override
        {
            for (int index = 0; index < childCount(); ++index)
            {
                auto* candidate = child(index);
                if (candidate != nullptr && candidate->rect().contains(x, y))
                    return candidate;
            }
            return nullptr;
        }

        [[nodiscard]] QAccessibleInterface* focusChild() const override
        {
            auto* calendar = calendarWidget();
            if (calendar == nullptr)
                return nullptr;

            if (calendar->hasFocus())
            {
                if (auto* cell = calendar->cellForDate(calendar->m_selectedDate); cell != nullptr)
                    return QAccessible::queryAccessibleInterface(cell);
            }

            auto* focus = QApplication::focusWidget();
            for (auto* cell : calendar->m_cells)
            {
                if (focus == cell || (focus != nullptr && cell->isAncestorOf(focus)))
                    return QAccessible::queryAccessibleInterface(cell);
            }
            return nullptr;
        }

        [[nodiscard]] int childCount() const override
        {
            return 49;
        }

        [[nodiscard]] int indexOfChild(const QAccessibleInterface* candidate) const override
        {
            if (candidate == nullptr)
                return -1;
            auto* calendar = calendarWidget();
            if (calendar == nullptr)
                return -1;
            const auto* object = candidate->object();
            for (int column = 0; column < 7; ++column)
            {
                if (calendar->m_weekdayHeaders[static_cast<std::size_t>(column)] == object)
                    return column;
            }
            for (int index = 0; index < 42; ++index)
            {
                if (calendar->m_cells[static_cast<std::size_t>(index)] == object)
                    return 7 + index;
            }
            return -1;
        }

        [[nodiscard]] QAccessibleInterface* child(const int index) const override
        {
            auto* calendar = calendarWidget();
            if (calendar == nullptr)
                return nullptr;
            if (index >= 0 && index < 7)
            {
                return QAccessible::queryAccessibleInterface(
                    calendar->m_weekdayHeaders[static_cast<std::size_t>(index)]);
            }
            if (index >= 7 && index < 49)
            {
                return QAccessible::queryAccessibleInterface(
                    calendar->m_cells[static_cast<std::size_t>(index - 7)]);
            }
            return nullptr;
        }

        [[nodiscard]] QString text(const QAccessible::Text type) const override
        {
            if (type == QAccessible::Name)
            {
                auto* calendar = calendarWidget();
                return calendar != nullptr ? calendar->m_title->text() : QString{};
            }
            return QAccessibleWidget::text(type);
        }

        [[nodiscard]] void* interface_cast(const QAccessible::InterfaceType type) override
        {
            if (type == QAccessible::TableInterface)
                return static_cast<QAccessibleTableInterface*>(this);
            if (type == QAccessible::SelectionInterface)
                return static_cast<QAccessibleSelectionInterface*>(this);
            return QAccessibleWidget::interface_cast(type);
        }

        [[nodiscard]] QAccessibleInterface* caption() const override
        {
            return nullptr;
        }

        [[nodiscard]] QAccessibleInterface* summary() const override
        {
            return nullptr;
        }

        [[nodiscard]] QAccessibleInterface* cellAt(const int row, const int column) const override
        {
            if (row < 0 || row >= rowCount() || column < 0 || column >= columnCount())
                return nullptr;
            return child(7 + row * 7 + column);
        }

        [[nodiscard]] int selectedCellCount() const override
        {
            return static_cast<int>(selectedCells().size());
        }

        [[nodiscard]] QList<QAccessibleInterface*> selectedCells() const override
        {
            QList<QAccessibleInterface*> result;
            auto* calendar = calendarWidget();
            if (calendar == nullptr)
                return result;
            if (auto* cell = calendar->cellForDate(calendar->m_selectedDate); cell != nullptr)
                result.push_back(QAccessible::queryAccessibleInterface(cell));
            return result;
        }

        [[nodiscard]] QString columnDescription(const int column) const override
        {
            auto* calendar = calendarWidget();
            if (calendar == nullptr || column < 0 || column >= 7)
                return {};
            return calendar->m_weekdayHeaders[static_cast<std::size_t>(column)]->accessibleName();
        }

        [[nodiscard]] QString rowDescription(const int row) const override
        {
            Q_UNUSED(row);
            return {};
        }

        [[nodiscard]] int selectedColumnCount() const override
        {
            return 0;
        }

        [[nodiscard]] int selectedRowCount() const override
        {
            return 0;
        }

        [[nodiscard]] int columnCount() const override
        {
            return 7;
        }

        [[nodiscard]] int rowCount() const override
        {
            return 6;
        }

        [[nodiscard]] QList<int> selectedColumns() const override
        {
            return {};
        }

        [[nodiscard]] QList<int> selectedRows() const override
        {
            return {};
        }

        [[nodiscard]] bool isColumnSelected(const int column) const override
        {
            Q_UNUSED(column);
            return false;
        }

        [[nodiscard]] bool isRowSelected(const int row) const override
        {
            Q_UNUSED(row);
            return false;
        }

        bool selectRow(const int row) override
        {
            Q_UNUSED(row);
            return false;
        }

        bool selectColumn(const int column) override
        {
            Q_UNUSED(column);
            return false;
        }

        bool unselectRow(const int row) override
        {
            Q_UNUSED(row);
            return false;
        }

        bool unselectColumn(const int column) override
        {
            Q_UNUSED(column);
            return false;
        }

        void modelChange(QAccessibleTableModelChangeEvent* event) override
        {
            Q_UNUSED(event);
        }

        [[nodiscard]] int selectedItemCount() const override
        {
            return selectedCellCount();
        }

        [[nodiscard]] QList<QAccessibleInterface*> selectedItems() const override
        {
            return selectedCells();
        }

        [[nodiscard]] bool isSelected(QAccessibleInterface* childItem) const override
        {
            return childItem != nullptr && childItem->tableCellInterface() != nullptr &&
                   childItem->tableCellInterface()->table() == this &&
                   childItem->tableCellInterface()->isSelected();
        }

        bool select(QAccessibleInterface* childItem) override
        {
            auto* calendar = calendarWidget();
            if (calendar == nullptr || childItem == nullptr)
                return false;
            auto* cell = accessibility::namedObject<DayCellWidget, QWidget>(
                childItem->object(), QLatin1StringView{"calendarDayCell"});
            if (cell == nullptr)
                return false;
            calendar->selectDate(cell->date());
            return true;
        }

        bool unselect(QAccessibleInterface* childItem) override
        {
            Q_UNUSED(childItem);
            return false;
        }

        bool selectAll() override
        {
            return false;
        }

        bool clear() override
        {
            return false;
        }

      private:
        [[nodiscard]] MonthCalendarWidget* calendarWidget() const
        {
            auto* grid = dynamic_cast<MonthCalendarGridWidget*>(object());
            return grid != nullptr ? qobject_cast<MonthCalendarWidget*>(grid->parentWidget())
                                   : nullptr;
        }
    };

    class AccessibleDayCell final : public QAccessibleWidget, public QAccessibleTableCellInterface
    {
      public:
        explicit AccessibleDayCell(DayCellWidget* cell) : QAccessibleWidget(cell, QAccessible::Cell)
        {
        }

        [[nodiscard]] QAccessibleInterface* childAt(const int x, const int y) const override
        {
            auto* cell = cellWidget();
            if (cell == nullptr)
                return nullptr;
            for (auto* button : directEventButtons(cell))
            {
                auto* candidate = QAccessible::queryAccessibleInterface(button);
                if (candidate != nullptr && candidate->rect().contains(x, y))
                    return candidate;
            }
            return nullptr;
        }

        [[nodiscard]] QAccessibleInterface* focusChild() const override
        {
            auto* cell = cellWidget();
            auto* focus = QApplication::focusWidget();
            if (cell == nullptr || focus == nullptr || !cell->isAncestorOf(focus))
                return nullptr;
            return QAccessible::queryAccessibleInterface(focus);
        }

        [[nodiscard]] int childCount() const override
        {
            auto* cell = cellWidget();
            return cell != nullptr ? static_cast<int>(directEventButtons(cell).size()) : 0;
        }

        [[nodiscard]] int indexOfChild(const QAccessibleInterface* candidate) const override
        {
            auto* cell = cellWidget();
            if (cell == nullptr || candidate == nullptr)
                return -1;
            const auto buttons = directEventButtons(cell);
            return static_cast<int>(
                buttons.indexOf(qobject_cast<QToolButton*>(candidate->object())));
        }

        [[nodiscard]] QAccessibleInterface* child(const int index) const override
        {
            auto* cell = cellWidget();
            if (cell == nullptr)
                return nullptr;
            const auto buttons = directEventButtons(cell);
            if (index < 0 || index >= buttons.size())
                return nullptr;
            return QAccessible::queryAccessibleInterface(buttons[index]);
        }

        [[nodiscard]] QString text(const QAccessible::Text type) const override
        {
            if (type == QAccessible::Name)
            {
                auto* cell = cellWidget();
                return cell != nullptr ? cell->accessibleName() : QString{};
            }
            return QAccessibleWidget::text(type);
        }

        [[nodiscard]] QAccessible::State state() const override
        {
            auto result = QAccessibleWidget::state();
            auto* cell = cellWidget();
            auto* calendar = calendarWidget();
            if (cell == nullptr || calendar == nullptr)
                return result;
            result.selectable = true;
            result.selected = cell->selected();
            result.focusable = true;
            result.focused = cell->selected() && calendar->hasFocus();
            result.readOnly = true;
            return result;
        }

        [[nodiscard]] void* interface_cast(const QAccessible::InterfaceType type) override
        {
            if (type == QAccessible::TableCellInterface)
                return static_cast<QAccessibleTableCellInterface*>(this);
            return QAccessibleWidget::interface_cast(type);
        }

        [[nodiscard]] QStringList actionNames() const override
        {
            return {QAccessibleActionInterface::setFocusAction()};
        }

        void doAction(const QString& actionName) override
        {
            if (actionName != QAccessibleActionInterface::setFocusAction())
                return;
            auto* cell = cellWidget();
            auto* calendar = calendarWidget();
            if (cell == nullptr || calendar == nullptr)
                return;
            calendar->selectDate(cell->date());
            calendar->setFocus(Qt::OtherFocusReason);
        }

        [[nodiscard]] QStringList keyBindingsForAction(const QString& actionName) const override
        {
            Q_UNUSED(actionName);
            return {};
        }

        [[nodiscard]] bool isSelected() const override
        {
            auto* cell = cellWidget();
            return cell != nullptr && cell->selected();
        }

        [[nodiscard]] QList<QAccessibleInterface*> columnHeaderCells() const override
        {
            QList<QAccessibleInterface*> result;
            auto* cell = cellWidget();
            auto* calendar = calendarWidget();
            if (cell == nullptr || calendar == nullptr)
                return result;
            result.push_back(QAccessible::queryAccessibleInterface(
                calendar->m_weekdayHeaders[static_cast<std::size_t>(columnIndex())]));
            return result;
        }

        [[nodiscard]] QList<QAccessibleInterface*> rowHeaderCells() const override
        {
            return {};
        }

        [[nodiscard]] int columnIndex() const override
        {
            auto* cell = cellWidget();
            return cell != nullptr ? cell->gridIndex() % 7 : -1;
        }

        [[nodiscard]] int rowIndex() const override
        {
            auto* cell = cellWidget();
            return cell != nullptr ? cell->gridIndex() / 7 : -1;
        }

        [[nodiscard]] int columnExtent() const override
        {
            return 1;
        }

        [[nodiscard]] int rowExtent() const override
        {
            return 1;
        }

        [[nodiscard]] QAccessibleInterface* table() const override
        {
            auto* grid = gridWidget();
            return grid != nullptr ? QAccessible::queryAccessibleInterface(grid) : nullptr;
        }

      private:
        [[nodiscard]] DayCellWidget* cellWidget() const
        {
            return accessibility::namedObject<DayCellWidget, QWidget>(
                object(), QLatin1StringView{"calendarDayCell"});
        }

        [[nodiscard]] MonthCalendarGridWidget* gridWidget() const
        {
            auto* cell = cellWidget();
            return cell != nullptr ? dynamic_cast<MonthCalendarGridWidget*>(cell->parentWidget())
                                   : nullptr;
        }

        [[nodiscard]] MonthCalendarWidget* calendarWidget() const
        {
            auto* grid = gridWidget();
            return grid != nullptr ? qobject_cast<MonthCalendarWidget*>(grid->parentWidget())
                                   : nullptr;
        }
    };

    namespace
    {
        [[nodiscard]] QAccessibleInterface* calendarAccessibleFactory(const QString& key,
                                                                      QObject* object)
        {
            if (auto* calendar = accessibility::factoryObject<MonthCalendarWidget>(key, object);
                calendar != nullptr)
                return new AccessibleMonthCalendar(calendar);
            if (auto* grid = accessibility::namedFactoryObject<MonthCalendarGridWidget, QWidget>(
                    key, object, QLatin1StringView{"calendarGrid"});
                grid != nullptr)
                return new AccessibleMonthCalendarGrid(grid);
            if (auto* cell = accessibility::namedFactoryObject<DayCellWidget, QWidget>(
                    key, object, QLatin1StringView{"calendarDayCell"});
                cell != nullptr)
                return new AccessibleDayCell(cell);
            if (auto* label = accessibility::namedFactoryObject<QLabel, QLabel>(
                    key, object, QLatin1StringView{"calendarWeekdayHeader"});
                label != nullptr)
                return new AccessibleCalendarHeader(label);
            return nullptr;
        }

        void ensureCalendarAccessibilityFactoryInstalled()
        {
            static const bool installed = []
            {
                QAccessible::installFactory(calendarAccessibleFactory);
                return true;
            }();
            Q_UNUSED(installed);
        }
    } // namespace

    MonthCalendarWidget::MonthCalendarWidget(QWidget* parent)
        : QWidget(parent), m_locale(QLocale{}),
          m_displayedMonth(QDate{QDate::currentDate().year(), QDate::currentDate().month(), 1}),
          m_selectedDate(QDate::currentDate())
    {
        ensureCalendarAccessibilityFactoryInstalled();
        setFocusPolicy(Qt::StrongFocus);
        auto* outer = new QVBoxLayout(this);
        m_title = new QLabel(this);
        m_title->setAlignment(Qt::AlignCenter);
        outer->addWidget(m_title);
        m_invitationBanner = new QWidget(this);
        m_invitationBanner->setObjectName(QStringLiteral("calendarInvitationBanner"));
        auto* invitationLayout = new QHBoxLayout(m_invitationBanner);
        invitationLayout->setContentsMargins(8, 4, 8, 4);
        m_invitationLabel = new QLabel(m_invitationBanner);
        m_invitationLabel->setObjectName(QStringLiteral("calendarInvitationBannerLabel"));
        invitationLayout->addWidget(m_invitationLabel, 1);
        m_viewInvitations = new QToolButton(m_invitationBanner);
        m_viewInvitations->setObjectName(QStringLiteral("calendarViewInvitations"));
        m_viewInvitations->setText(i18n("View invitations"));
        m_viewInvitations->setAccessibleName(i18n("View pending calendar invitations"));
        m_viewInvitations->setPopupMode(QToolButton::InstantPopup);
        m_invitationMenu = new QMenu(m_viewInvitations);
        m_invitationMenu->setObjectName(QStringLiteral("calendarInvitationMenu"));
        m_viewInvitations->setMenu(m_invitationMenu);
        invitationLayout->addWidget(m_viewInvitations);
        m_invitationBanner->hide();
        outer->addWidget(m_invitationBanner);
        m_calendarMenu = new QMenu(this);
        m_gridHost = new MonthCalendarGridWidget(this);
        m_grid = new QGridLayout(m_gridHost);
        m_grid->setContentsMargins(0, 0, 0, 0);
        m_grid->setSpacing(0);
        for (int column = 0; column < 7; ++column)
        {
            m_grid->setColumnStretch(column, 1);
            m_weekdayHeaders[static_cast<std::size_t>(column)] = new QLabel(m_gridHost);
            m_weekdayHeaders[static_cast<std::size_t>(column)]->setObjectName(
                QStringLiteral("calendarWeekdayHeader"));
            m_weekdayHeaders[static_cast<std::size_t>(column)]->setAlignment(Qt::AlignCenter);
            m_weekdayHeaders[static_cast<std::size_t>(column)]->setSizePolicy(
                QSizePolicy::Ignored, QSizePolicy::Preferred);
            m_grid->addWidget(m_weekdayHeaders[static_cast<std::size_t>(column)], 0, column);
        }
        for (int index = 0; index < 42; ++index)
        {
            auto* cell = new DayCellWidget(index, m_gridHost);
            cell->clicked = [this](const QDate& date)
            {
                selectDate(date);
                Q_EMIT dayAgendaRequested(date, {}, {}, {});
            };
            cell->eventActivated = [this](const QDate& date, const std::string& accountId,
                                          const std::string& eventId,
                                          const std::optional<std::string>& recurrenceId)
            {
                selectDate(date);
                Q_EMIT dayAgendaRequested(
                    date, QString::fromStdString(accountId), QString::fromStdString(eventId),
                    QString::fromStdString(recurrenceId.value_or(std::string{})));
            };
            cell->eventContextMenuRequested =
                [this](const QPoint& globalPosition, const std::string& accountId,
                       const std::string& eventId, const std::optional<std::string>& recurrenceId)
            {
                Q_EMIT eventContextMenuRequested(
                    globalPosition, QString::fromStdString(accountId),
                    QString::fromStdString(eventId),
                    QString::fromStdString(recurrenceId.value_or(std::string{})));
            };
            cell->overflowActivated = [this](const QDate& date)
            {
                selectDate(date);
                Q_EMIT dayAgendaRequested(date, {}, {}, {});
            };
            m_cells[static_cast<std::size_t>(index)] = cell;
            m_grid->addWidget(cell, 1 + index / 7, index % 7);
        }
        m_timeGrid = new CalendarTimeGridWidget(this);
        connect(m_timeGrid, &CalendarTimeGridWidget::dayActivated, this,
                [this](const QDate& date)
                {
                    selectDate(date);
                    Q_EMIT dayAgendaRequested(date, {}, {}, {});
                });
        connect(m_timeGrid, &CalendarTimeGridWidget::eventActivated, this,
                [this](const QDate& date, const QString& accountId, const QString& eventId,
                       const QString& recurrenceId)
                {
                    selectDate(date);
                    Q_EMIT dayAgendaRequested(date, accountId, eventId, recurrenceId);
                });
        connect(m_timeGrid, &CalendarTimeGridWidget::eventContextMenuRequested, this,
                &MonthCalendarWidget::eventContextMenuRequested);
        connect(m_timeGrid, &CalendarTimeGridWidget::newEventRequested, this,
                &MonthCalendarWidget::emptyTimeActivated);
        // Both views stay direct children so the month grid keeps its place in the accessibility
        // tree; only the active one is shown.
        outer->addWidget(m_gridHost, 1);
        outer->addWidget(m_timeGrid, 1);
        m_timeGrid->hide();
        rebuildDates();
    }

    void MonthCalendarWidget::setViewMode(const CalendarViewMode mode)
    {
        if (mode == m_viewMode)
            return;
        m_viewMode = mode;
        m_displayedMonth = QDate{m_selectedDate.year(), m_selectedDate.month(), 1};
        m_gridHost->setVisible(mode == CalendarViewMode::Month);
        m_timeGrid->setVisible(mode != CalendarViewMode::Month);
        rebuildDates();
        notifyAccessibilityGridChanged();
        Q_EMIT viewModeChanged(mode);
    }

    void MonthCalendarWidget::showDate(const QDate& date)
    {
        if (!date.isValid())
            return;
        // A month view shows the date's own month, not a neighbouring month whose grid spills
        // over onto it.
        if (m_viewMode == CalendarViewMode::Month)
            setDisplayedMonth(date);
        selectDate(date);
    }

    void MonthCalendarWidget::setLocale(const QLocale& locale)
    {
        m_locale = locale;
        rebuildDates();
        notifyAccessibilityGridChanged();
    }

    void MonthCalendarWidget::setDisplayedMonth(const QDate& month)
    {
        if (!month.isValid())
            return;

        const QDate targetMonth{month.year(), month.month(), 1};
        if (targetMonth == m_displayedMonth)
            return;

        const auto previousSelection = m_selectedDate;
        m_displayedMonth = targetMonth;
        if (m_selectedDate.year() != targetMonth.year() ||
            m_selectedDate.month() != targetMonth.month())
        {
            m_selectedDate = QDate{targetMonth.year(), targetMonth.month(),
                                   std::min(m_selectedDate.day(), targetMonth.daysInMonth())};
        }
        rebuildDates();
        notifyAccessibilityGridChanged();
        if (m_selectedDate != previousSelection)
            Q_EMIT selectionChanged(m_selectedDate);
    }

    void MonthCalendarWidget::setEvents(std::vector<MonthEvent> events)
    {
        m_events = std::move(events);
        applyCalendarColors();
        updateEventPresentation();
        Q_EMIT eventPresentationChanged();
    }

    void MonthCalendarWidget::setCalendars(std::vector<CalendarDisplay> calendars)
    {
        m_calendars = std::move(calendars);
        applyCalendarColors();
        rebuildCalendarMenu();
        updateEventPresentation();
    }

    void MonthCalendarWidget::setPresentation(std::vector<CalendarDisplay> calendars,
                                              std::vector<MonthEvent> events)
    {
        m_calendars = std::move(calendars);
        m_events = std::move(events);
        applyCalendarColors();
        rebuildCalendarMenu();
        updateEventPresentation();
        Q_EMIT eventPresentationChanged();
    }

    void MonthCalendarWidget::setCalendarAccounts(std::vector<CalendarAccountDisplay> accounts)
    {
        m_calendarAccounts = std::move(accounts);
    }

    void
    MonthCalendarWidget::setPendingInvitations(std::vector<PendingInvitationDisplay> invitations)
    {
        std::ranges::sort(invitations,
                          [](const auto& left, const auto& right)
                          {
                              if (left.displayTime != right.displayTime)
                                  return left.displayTime < right.displayTime;
                              return left.title.localeAwareCompare(right.title) < 0;
                          });
        m_invitationMenu->clear();
        for (const auto& invitation : invitations)
        {
            const auto when =
                invitation.allDay
                    ? m_locale.toString(invitation.displayTime.date(), QLocale::ShortFormat)
                    : m_locale.toString(invitation.displayTime, QLocale::ShortFormat);
            QString label =
                i18nc("pending invitation menu item", "%1 — %2", invitation.title, when);
            if (!invitation.organizer.isEmpty())
                label = i18nc("pending invitation menu item with organizer", "%1 — %2 — %3",
                              invitation.title, when, invitation.organizer);
            auto* action = m_invitationMenu->addAction(label);
            connect(action, &QAction::triggered, this,
                    [this, invitation]
                    {
                        Q_EMIT pendingInvitationActivated(invitation.accountId, invitation.eventId,
                                                          invitation.recurrenceId,
                                                          invitation.navigationDate);
                    });
        }
        const auto count = static_cast<int>(invitations.size());
        m_invitationLabel->setText(i18ncp("calendar invitation banner",
                                          "%1 invitation awaiting response",
                                          "%1 invitations awaiting response", count));
        m_invitationBanner->setVisible(count > 0);
    }

    void MonthCalendarWidget::applicationPaletteChanged()
    {
        for (int index = 0; index < 42; ++index)
        {
            const auto date = cellDate(index);
            m_cells[static_cast<std::size_t>(index)]->setDate(
                date, date.month() != m_displayedMonth.month(), date == m_selectedDate, m_locale);
        }
        applyCalendarColors();
        rebuildCalendarMenu();
        updateEventPresentation();
        Q_EMIT eventPresentationChanged();
    }

    QColor MonthCalendarWidget::defaultCalendarColor(const CalendarDisplay& calendar) const
    {
        if (calendar.color.isValid())
            return calendar.color;
        return automaticCalendarColor(calendar.ownerAccountId, calendar.accountId,
                                      calendar.calendarId,
                                      palette().color(QPalette::Active, QPalette::Base));
    }

    QColor MonthCalendarWidget::effectiveCalendarColor(const std::string& calendarId) const
    {
        const auto calendar = std::ranges::find(m_calendars, calendarId, &CalendarDisplay::id);
        if (calendar != m_calendars.end())
            return defaultCalendarColor(*calendar);
        return automaticCalendarColor({}, {}, calendarId,
                                      palette().color(QPalette::Active, QPalette::Base));
    }

    void MonthCalendarWidget::applyCalendarColors()
    {
        for (auto& event : m_events)
            event.color = effectiveCalendarColor(event.calendarId);
    }

    void MonthCalendarWidget::rebuildCalendarMenu()
    {
        m_calendarMenu->clear();
        for (const auto& account : m_calendarAccounts)
        {
            m_calendarMenu->addSection(account.name);
            for (const auto& calendar : m_calendars)
            {
                if (calendar.accountId != account.id)
                    continue;
                auto* action = m_calendarMenu->addAction(
                    colorSwatch(effectiveCalendarColor(calendar.id)), calendar.name);
                action->setCheckable(true);
                action->setChecked(calendar.subscribed);
                connect(action, &QAction::toggled, this,
                        [this, action,
                         identity = CalendarIdentity{.ownerAccountId = calendar.ownerAccountId,
                                                     .accountId = calendar.accountId,
                                                     .calendarId = calendar.calendarId}](
                            const bool subscribed)
                        {
                            action->setEnabled(false);
                            Q_EMIT calendarSubscriptionChanged(identity, subscribed);
                        });
            }
        }
        auto* destinations = m_calendarMenu->addMenu(i18n("Default for New Events"));
        auto* destinationGroup = new QActionGroup(destinations);
        destinationGroup->setExclusive(true);
        for (const auto& account : m_calendarAccounts)
        {
            bool accountAdded = false;
            for (const auto& calendar : m_calendars)
            {
                if (calendar.accountId != account.id || !calendar.subscribed)
                    continue;
                if (!accountAdded)
                {
                    destinations->addSection(account.name);
                    accountAdded = true;
                }
                auto* action = destinations->addAction(calendar.name);
                action->setCheckable(true);
                action->setChecked(calendar.defaultDestination);
                action->setEnabled(calendar.writable);
                destinationGroup->addAction(action);
                connect(action, &QAction::triggered, this,
                        [this, ownerAccountId = calendar.ownerAccountId,
                         accountId = calendar.accountId, calendarId = calendar.calendarId]
                        {
                            Q_EMIT defaultCalendarChanged(QString::fromStdString(ownerAccountId),
                                                          QString::fromStdString(accountId),
                                                          QString::fromStdString(calendarId));
                        });
            }
        }
        if (!m_calendars.empty())
            m_calendarMenu->addSeparator();
        auto* manage = m_calendarMenu->addAction(QIcon::fromTheme(QStringLiteral("configure")),
                                                 i18n("Manage Calendars…"));
        connect(manage, &QAction::triggered, this, &MonthCalendarWidget::manageCalendars);
    }

    void MonthCalendarWidget::manageCalendars()
    {
        QDialog dialog{this};
        dialog.setWindowTitle(i18n("Manage Calendars"));
        dialog.resize(480, 360);
        auto* layout = new QVBoxLayout(&dialog);
        auto* list = new QListWidget(&dialog);
        std::unordered_map<std::string, QColor> pendingColors;
        std::unordered_map<std::string,
                           std::unordered_map<std::string, javelin::jmap::calendar::Alert>>
            pendingAlertsWithTime;
        std::unordered_map<std::string,
                           std::unordered_map<std::string, javelin::jmap::calendar::Alert>>
            pendingAlertsWithoutTime;
        pendingColors.reserve(m_calendars.size());
        pendingAlertsWithTime.reserve(m_calendars.size());
        pendingAlertsWithoutTime.reserve(m_calendars.size());
        for (const auto& calendar : m_calendars)
        {
            const auto label = m_calendarAccounts.size() > 1
                                   ? i18nc("@item calendar and account", "%1 — %2", calendar.name,
                                           calendar.accountName)
                                   : calendar.name;
            auto* item =
                new QListWidgetItem(colorSwatch(effectiveCalendarColor(calendar.id)), label, list);
            item->setData(Qt::UserRole, QString::fromStdString(calendar.id));
            item->setData(Qt::UserRole + 1, calendar.deletable);
            item->setData(Qt::UserRole + 2, calendar.canSetColor);
            item->setData(Qt::UserRole + 3, calendar.canSetDefaultAlerts);
            pendingColors.emplace(calendar.id, calendar.color);
            pendingAlertsWithTime.emplace(calendar.id, calendar.defaultAlertsWithTime);
            pendingAlertsWithoutTime.emplace(calendar.id, calendar.defaultAlertsWithoutTime);
        }
        layout->addWidget(list);
        auto* controls = new QHBoxLayout();
        auto* addCalendar = new QPushButton(QIcon::fromTheme(QStringLiteral("list-add")),
                                            i18nc("@action:button", "Add…"), &dialog);
        addCalendar->setEnabled(!m_calendarAccounts.empty());
        auto* deleteCalendar = new QPushButton(QIcon::fromTheme(QStringLiteral("edit-delete")),
                                               i18nc("@action:button", "Delete"), &dialog);
        auto* notifications = new QPushButton(QIcon::fromTheme(QStringLiteral("appointment-new")),
                                              i18nc("@action:button", "Notifications…"), &dialog);
        auto* colorButton = new QToolButton(&dialog);
        colorButton->setIcon(QIcon::fromTheme(QStringLiteral("color-management")));
        colorButton->setText(i18nc("@action:button", "Color"));
        colorButton->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
        colorButton->setPopupMode(QToolButton::InstantPopup);
        auto* colorMenu = new QMenu(colorButton);
        auto* chooseColor = colorMenu->addAction(i18nc("@action:inmenu", "Choose Color…"));
        auto* resetColor = colorMenu->addAction(i18nc("@action:inmenu", "Use Automatic Color"));
        colorButton->setMenu(colorMenu);
        deleteCalendar->setEnabled(false);
        notifications->setEnabled(false);
        colorButton->setEnabled(false);
        controls->addWidget(addCalendar);
        controls->addWidget(deleteCalendar);
        controls->addSpacing(12);
        controls->addWidget(notifications);
        controls->addWidget(colorButton);
        controls->addStretch(1);
        layout->addLayout(controls);
        connect(
            list, &QListWidget::currentItemChanged, &dialog,
            [colorButton, notifications, deleteCalendar](QListWidgetItem* current, QListWidgetItem*)
            {
                colorButton->setEnabled(current != nullptr &&
                                        current->data(Qt::UserRole + 2).toBool());
                notifications->setEnabled(current != nullptr &&
                                          current->data(Qt::UserRole + 3).toBool());
                deleteCalendar->setEnabled(current != nullptr &&
                                           current->data(Qt::UserRole + 1).toBool());
            });
        connect(addCalendar, &QPushButton::clicked, &dialog,
                [this, &dialog]
                {
                    if (m_calendarAccounts.empty())
                        return;
                    bool accepted = false;
                    const auto name =
                        QInputDialog::getText(&dialog, i18n("Create Calendar"), i18n("Name:"),
                                              QLineEdit::Normal, {}, &accepted);
                    if (!accepted)
                        return;
                    const auto trimmedName = name.trimmed();
                    if (trimmedName.isEmpty())
                    {
                        QMessageBox::warning(&dialog, i18n("Create Calendar"),
                                             i18n("Enter a calendar name."));
                        return;
                    }
                    std::size_t accountIndex = 0;
                    if (m_calendarAccounts.size() > 1)
                    {
                        QStringList names;
                        for (const auto& account : m_calendarAccounts)
                            names.push_back(account.name);
                        const auto selected =
                            QInputDialog::getItem(&dialog, i18n("Create Calendar"),
                                                  i18n("Account:"), names, 0, false, &accepted);
                        if (!accepted)
                            return;
                        const auto found = std::ranges::find(names, selected);
                        accountIndex =
                            static_cast<std::size_t>(std::distance(names.begin(), found));
                    }
                    const auto& account = m_calendarAccounts[accountIndex];
                    const auto suggestedColor =
                        automaticCalendarColor({}, account.id, trimmedName.toStdString(),
                                               palette().color(QPalette::Active, QPalette::Base));
                    const auto color =
                        QColorDialog::getColor(suggestedColor, &dialog, i18n("Calendar Color"));
                    if (!color.isValid())
                        return;
                    Q_EMIT calendarCreationRequested(QString::fromStdString(account.id),
                                                     trimmedName, color.name());
                    dialog.accept();
                });
        connect(deleteCalendar, &QPushButton::clicked, &dialog,
                [this, list, &dialog]
                {
                    auto* item = list->currentItem();
                    if (item == nullptr)
                        return;
                    QMessageBox prompt{
                        QMessageBox::Warning,
                        i18n("Delete Calendar"),
                        i18n("Delete “%1”? Events that belong only to this calendar will also be "
                             "deleted. This cannot be undone.",
                             item->text()),
                        QMessageBox::NoButton,
                        &dialog,
                    };
                    auto* deleteButton = prompt.addButton(i18nc("@action:button", "Delete"),
                                                          QMessageBox::DestructiveRole);
                    prompt.addButton(QMessageBox::Cancel);
                    prompt.exec();
                    if (prompt.clickedButton() != deleteButton)
                        return;
                    const auto id = item->data(Qt::UserRole).toString().toStdString();
                    const auto calendar = std::ranges::find(m_calendars, id, &CalendarDisplay::id);
                    if (calendar == m_calendars.end())
                        return;
                    Q_EMIT calendarDeletionRequested(
                        CalendarIdentity{.ownerAccountId = calendar->ownerAccountId,
                                         .accountId = calendar->accountId,
                                         .calendarId = calendar->calendarId});
                    dialog.accept();
                });
        connect(notifications, &QPushButton::clicked, &dialog,
                [this, list, &dialog, &pendingAlertsWithTime, &pendingAlertsWithoutTime]
                {
                    auto* item = list->currentItem();
                    if (item == nullptr || !item->data(Qt::UserRole + 3).toBool())
                        return;
                    const auto id = item->data(Qt::UserRole).toString().toStdString();
                    const auto calendar = std::ranges::find(m_calendars, id, &CalendarDisplay::id);
                    if (calendar == m_calendars.end())
                        return;
                    auto withTime = pendingAlertsWithTime.find(id);
                    auto withoutTime = pendingAlertsWithoutTime.find(id);
                    if (withTime == pendingAlertsWithTime.end() ||
                        withoutTime == pendingAlertsWithoutTime.end())
                        return;

                    CalendarDefaultNotificationsDialog notificationDialog{
                        calendar->name, withTime->second, withoutTime->second, false, &dialog};
                    if (notificationDialog.exec() != QDialog::Accepted)
                        return;
                    pendingAlertsWithTime.insert_or_assign(id, notificationDialog.alertsWithTime());
                    pendingAlertsWithoutTime.insert_or_assign(
                        id, notificationDialog.alertsWithoutTime());
                });
        connect(
            chooseColor, &QAction::triggered, &dialog,
            [this, list, &dialog, &pendingColors]
            {
                auto* item = list->currentItem();
                if (item == nullptr || !item->data(Qt::UserRole + 2).toBool())
                    return;
                const auto id = item->data(Qt::UserRole).toString().toStdString();
                const auto calendar = std::ranges::find(m_calendars, id, &CalendarDisplay::id);
                if (calendar == m_calendars.end())
                    return;
                const auto pending = pendingColors.find(id);
                const auto initial =
                    pending != pendingColors.end() && pending->second.isValid()
                        ? pending->second
                        : automaticCalendarColor(calendar->ownerAccountId, calendar->accountId,
                                                 calendar->calendarId,
                                                 palette().color(QPalette::Active, QPalette::Base));
                const auto color = QColorDialog::getColor(initial, &dialog, i18n("Calendar Color"));
                if (!color.isValid())
                    return;
                pendingColors.insert_or_assign(id, color);
                item->setIcon(colorSwatch(color));
            });
        connect(resetColor, &QAction::triggered, &dialog,
                [this, list, &pendingColors]
                {
                    auto* item = list->currentItem();
                    if (item == nullptr || !item->data(Qt::UserRole + 2).toBool())
                        return;
                    const auto id = item->data(Qt::UserRole).toString().toStdString();
                    const auto calendar = std::ranges::find(m_calendars, id, &CalendarDisplay::id);
                    if (calendar == m_calendars.end())
                        return;
                    pendingColors.insert_or_assign(id, QColor{});
                    item->setIcon(colorSwatch(automaticCalendarColor(
                        calendar->ownerAccountId, calendar->accountId, calendar->calendarId,
                        palette().color(QPalette::Active, QPalette::Base))));
                });
        auto* buttons =
            new QDialogButtonBox(QDialogButtonBox::Save | QDialogButtonBox::Cancel, &dialog);
        connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
        connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
        layout->addWidget(buttons);
        if (dialog.exec() != QDialog::Accepted)
            return;

        std::vector<CalendarColorEdit> colorChanges;
        for (const auto& calendar : m_calendars)
        {
            const auto pending = pendingColors.find(calendar.id);
            if (pending == pendingColors.end() || pending->second == calendar.color)
                continue;
            colorChanges.push_back({
                .calendar = {.ownerAccountId = calendar.ownerAccountId,
                             .accountId = calendar.accountId,
                             .calendarId = calendar.calendarId},
                .color = pending->second.isValid()
                             ? std::optional{pending->second.name(QColor::HexRgb).toStdString()}
                             : std::nullopt,
            });
        }
        std::vector<CalendarDefaultAlertsEdit> alertChanges;
        for (const auto& calendar : m_calendars)
        {
            const auto withTime = pendingAlertsWithTime.find(calendar.id);
            const auto withoutTime = pendingAlertsWithoutTime.find(calendar.id);
            if (withTime == pendingAlertsWithTime.end() ||
                withoutTime == pendingAlertsWithoutTime.end() ||
                (withTime->second == calendar.defaultAlertsWithTime &&
                 withoutTime->second == calendar.defaultAlertsWithoutTime))
                continue;
            alertChanges.push_back({
                .calendar = {.ownerAccountId = calendar.ownerAccountId,
                             .accountId = calendar.accountId,
                             .calendarId = calendar.calendarId},
                .withTime = withTime->second,
                .withoutTime = withoutTime->second,
            });
        }
        if (!colorChanges.empty() || !alertChanges.empty())
            Q_EMIT calendarManagerChangesSaved(std::move(colorChanges), std::move(alertChanges));
    }

    CalendarViewMode MonthCalendarWidget::viewMode() const
    {
        return m_viewMode;
    }
    QDate MonthCalendarWidget::displayedMonth() const
    {
        return m_displayedMonth;
    }
    QDate MonthCalendarWidget::selectedDate() const
    {
        return m_selectedDate;
    }
    QDate MonthCalendarWidget::anchorDate() const
    {
        // The month grid stays on its displayed month while the selection visits adjacent-month
        // cells; the week and day views follow the selection.
        return m_viewMode == CalendarViewMode::Month ? m_displayedMonth : m_selectedDate;
    }
    QDate MonthCalendarWidget::visibleStart() const
    {
        return calendarVisibleRange(m_viewMode, anchorDate(), m_locale).start;
    }
    QDate MonthCalendarWidget::visibleEnd() const
    {
        return calendarVisibleRange(m_viewMode, anchorDate(), m_locale).end;
    }
    QDate MonthCalendarWidget::cellDate(const int index) const
    {
        if (index < 0 || index >= 42)
            return {};
        return monthGridCellDate(m_displayedMonth, m_locale, index);
    }
    int MonthCalendarWidget::cellCount() const
    {
        return 42;
    }
    std::vector<MonthEvent> MonthCalendarWidget::eventsForDate(const QDate& date) const
    {
        std::vector<MonthEvent> result;
        for (const auto& event : m_events)
        {
            if (event.start.date() <= date && eventLastDate(event) >= date)
                result.push_back(event);
        }
        return result;
    }

    QMenu* MonthCalendarWidget::calendarMenu() const
    {
        return m_calendarMenu;
    }

    void MonthCalendarWidget::showPrevious()
    {
        if (m_viewMode == CalendarViewMode::Month)
            setDisplayedMonth(m_displayedMonth.addMonths(-1));
        else
            selectDate(calendarSteppedDate(m_viewMode, m_selectedDate, -1));
    }
    void MonthCalendarWidget::createEvent()
    {
        const QDateTime start{m_selectedDate, QTime{9, 0}};
        Q_EMIT emptyTimeActivated(start, start.addSecs(60 * 60));
    }
    void MonthCalendarWidget::showNext()
    {
        if (m_viewMode == CalendarViewMode::Month)
            setDisplayedMonth(m_displayedMonth.addMonths(1));
        else
            selectDate(calendarSteppedDate(m_viewMode, m_selectedDate, 1));
    }
    void MonthCalendarWidget::showToday()
    {
        if (m_viewMode != CalendarViewMode::Month)
        {
            selectDate(QDate::currentDate());
            return;
        }
        const auto previousSelection = m_selectedDate;
        const auto previousMonth = m_displayedMonth;
        m_selectedDate = QDate::currentDate();
        m_displayedMonth = QDate{m_selectedDate.year(), m_selectedDate.month(), 1};
        rebuildDates();
        if (m_displayedMonth != previousMonth)
            notifyAccessibilityGridChanged();
        else if (m_selectedDate != previousSelection)
            notifyAccessibilitySelectionChanged();
        if (m_selectedDate != previousSelection)
            Q_EMIT selectionChanged(m_selectedDate);
    }

    void MonthCalendarWidget::showDatePicker()
    {
        QDialog dialog{this};
        dialog.setWindowTitle(i18n("Go to Date"));
        auto* layout = new QVBoxLayout(&dialog);
        auto* picker = new KDatePicker(m_selectedDate, &dialog);
        picker->setAccessibleName(i18n("Date to show"));
        layout->addWidget(picker);
        auto* buttons =
            new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dialog);
        connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
        connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
        layout->addWidget(buttons);
        if (dialog.exec() != QDialog::Accepted)
            return;
        showDate(picker->date());
    }

    void MonthCalendarWidget::setSelectedDateFromAgenda(const QDate& date)
    {
        selectDate(date);
    }

    void MonthCalendarWidget::keyPressEvent(QKeyEvent* event)
    {
        int days = 0;
        if (event->key() == Qt::Key_Left)
            days = -1;
        else if (event->key() == Qt::Key_Right)
            days = 1;
        else if (event->key() == Qt::Key_Up)
            days = -7;
        else if (event->key() == Qt::Key_Down)
            days = 7;
        else if (event->key() == Qt::Key_PageUp)
        {
            showPrevious();
            return;
        }
        else if (event->key() == Qt::Key_PageDown)
        {
            showNext();
            return;
        }
        else if (event->key() == Qt::Key_Return || event->key() == Qt::Key_Enter)
        {
            Q_EMIT dayAgendaRequested(m_selectedDate, {}, {}, {});
            return;
        }
        else
        {
            QWidget::keyPressEvent(event);
            return;
        }
        selectDate(m_selectedDate.addDays(days));
    }

    void MonthCalendarWidget::focusInEvent(QFocusEvent* event)
    {
        QWidget::focusInEvent(event);
        if (!QAccessible::isActive() || m_viewMode != CalendarViewMode::Month)
            return;
        if (auto* cell = cellForDate(m_selectedDate); cell != nullptr)
        {
            QAccessibleEvent focusEvent{cell, QAccessible::Focus};
            QAccessible::updateAccessibility(&focusEvent);
        }
    }

    void MonthCalendarWidget::resizeEvent(QResizeEvent* event)
    {
        QWidget::resizeEvent(event);
        // The time grid lays itself out; only month cells choose how many events fit.
        if (m_viewMode == CalendarViewMode::Month)
            scheduleEventPresentationUpdate();
    }

    void MonthCalendarWidget::changeEvent(QEvent* event)
    {
        QWidget::changeEvent(event);
        if (event->type() == QEvent::FontChange || event->type() == QEvent::ApplicationFontChange ||
            event->type() == QEvent::PaletteChange ||
            event->type() == QEvent::ApplicationPaletteChange ||
            event->type() == QEvent::StyleChange)
            scheduleEventPresentationUpdate();
    }

    void MonthCalendarWidget::scheduleEventPresentationUpdate()
    {
        if (m_eventPresentationUpdatePending)
            return;
        m_eventPresentationUpdatePending = true;
        QTimer::singleShot(0, this,
                           [this]
                           {
                               m_eventPresentationUpdatePending = false;
                               updateEventPresentation();
                           });
    }

    void MonthCalendarWidget::rebuildDates()
    {
        m_title->setText(calendarViewTitle(m_viewMode, anchorDate(), m_locale));
        const auto firstDay = static_cast<int>(m_locale.firstDayOfWeek());
        for (int column = 0; column < 7; ++column)
        {
            const auto day = ((firstDay - 1 + column) % 7) + 1;
            auto* header = m_weekdayHeaders[static_cast<std::size_t>(column)];
            header->setText(m_locale.dayName(day, QLocale::ShortFormat));
            header->setAccessibleName(m_locale.dayName(day, QLocale::LongFormat));
        }
        if (m_viewMode == CalendarViewMode::Month)
        {
            for (int index = 0; index < 42; ++index)
            {
                const auto date = cellDate(index);
                m_cells[static_cast<std::size_t>(index)]->setDate(
                    date, date.month() != m_displayedMonth.month(), date == m_selectedDate,
                    m_locale);
            }
        }
        updateEventPresentation();
        Q_EMIT visibleIntervalChanged(visibleStart(), visibleEnd());
    }

    void MonthCalendarWidget::updateEventPresentation()
    {
        if (m_viewMode != CalendarViewMode::Month)
        {
            const auto range = calendarVisibleRange(m_viewMode, anchorDate(), m_locale);
            std::vector<QDate> days;
            for (auto day = range.start; day < range.end; day = day.addDays(1))
                days.push_back(day);
            m_timeGrid->setPresentation(std::move(days), m_selectedDate, m_locale, m_events);
            return;
        }
        for (int index = 0; index < 42; ++index)
        {
            const auto date = cellDate(index);
            std::vector<const MonthEvent*> matching;
            for (const auto& event : m_events)
            {
                if (event.start.date() <= date && eventLastDate(event) >= date)
                    matching.push_back(&event);
            }
            std::ranges::sort(matching,
                              [](const auto* left, const auto* right)
                              {
                                  if (left->allDay != right->allDay)
                                      return left->allDay;
                                  const auto leftMultiDay =
                                      eventLastDate(*left) > left->start.date();
                                  const auto rightMultiDay =
                                      eventLastDate(*right) > right->start.date();
                                  if (leftMultiDay != rightMultiDay)
                                      return leftMultiDay;
                                  if (left->start != right->start)
                                      return left->start < right->start;
                                  return left->title.localeAwareCompare(right->title) < 0;
                              });
            auto* cell = m_cells[static_cast<std::size_t>(index)];
            const auto visible = cell->visibleEventCount(matching.size());
            cell->updateEvents(matching, visible);
        }
    }

    void MonthCalendarWidget::selectDate(const QDate& date)
    {
        if (!date.isValid() || date == m_selectedDate)
            return;

        const auto gridChanged = date < visibleStart() || date >= visibleEnd();
        m_selectedDate = date;
        if (m_viewMode != CalendarViewMode::Month)
            m_displayedMonth = QDate{date.year(), date.month(), 1};
        if (gridChanged)
        {
            m_displayedMonth = QDate{date.year(), date.month(), 1};
            rebuildDates();
            notifyAccessibilityGridChanged();
        }
        else if (m_viewMode != CalendarViewMode::Month)
        {
            m_timeGrid->setSelectedDate(date);
        }
        else
        {
            for (int index = 0; index < 42; ++index)
            {
                const auto cellDate = this->cellDate(index);
                m_cells[static_cast<std::size_t>(index)]->setDate(
                    cellDate, cellDate.month() != m_displayedMonth.month(),
                    cellDate == m_selectedDate, m_locale);
            }
            notifyAccessibilitySelectionChanged();
        }
        Q_EMIT selectionChanged(date);
    }

    DayCellWidget* MonthCalendarWidget::cellForDate(const QDate& date) const
    {
        for (auto* cell : m_cells)
        {
            if (cell->date() == date)
                return cell;
        }
        return nullptr;
    }

    void MonthCalendarWidget::notifyAccessibilityGridChanged()
    {
        if (!QAccessible::isActive() || m_viewMode != CalendarViewMode::Month)
            return;

        QAccessibleEvent nameChanged{m_gridHost, QAccessible::NameChanged};
        QAccessible::updateAccessibility(&nameChanged);
        QAccessibleTableModelChangeEvent modelChanged{m_gridHost,
                                                      QAccessibleTableModelChangeEvent::ModelReset};
        QAccessible::updateAccessibility(&modelChanged);
        if (hasFocus())
        {
            if (auto* cell = cellForDate(m_selectedDate); cell != nullptr)
            {
                QAccessibleEvent focusChanged{cell, QAccessible::Focus};
                QAccessible::updateAccessibility(&focusChanged);
            }
        }
    }

    void MonthCalendarWidget::notifyAccessibilitySelectionChanged()
    {
        if (!QAccessible::isActive() || m_viewMode != CalendarViewMode::Month)
            return;

        QAccessibleEvent selectionChanged{m_gridHost, QAccessible::SelectionWithin};
        QAccessible::updateAccessibility(&selectionChanged);
        if (hasFocus())
        {
            if (auto* cell = cellForDate(m_selectedDate); cell != nullptr)
            {
                QAccessibleEvent focusChanged{cell, QAccessible::Focus};
                QAccessible::updateAccessibility(&focusChanged);
            }
        }
    }

} // namespace javelin::gui::calendar
