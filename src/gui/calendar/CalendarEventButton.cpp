#include "gui/calendar/CalendarEventButton.h"
#include "gui/accessibility/AccessibleFactory.h"
#include "gui/calendar/MonthCalendarLayout.h"

#include <QAccessible>
#include <QAccessibleWidget>
#include <QContextMenuEvent>
#include <QPaintEvent>
#include <QPalette>
#include <QResizeEvent>
#include <QStyleOptionToolButton>
#include <QStylePainter>
#include <QTextLayout>
#include <QTextOption>

#include <algorithm>
#include <array>
#include <cmath>
#include <vector>

namespace javelin::gui::calendar
{
    namespace
    {
        // Matches the horizontal padding and border allowance of the button style sheet.
        constexpr int TextHorizontalInset = 4;
        constexpr int TextVerticalInset = 1;

        /// Draws `text` word-wrapped into `area`, eliding the last line that fits when the
        /// whole text does not. At least one line is drawn however short the area is.
        void drawWrappedText(QPainter& painter, const QRect& area, const QString& text,
                             const QFont& font)
        {
            if (area.width() <= 0 || text.isEmpty())
                return;
            QTextLayout layout{text, font, painter.device()};
            QTextOption option;
            option.setWrapMode(QTextOption::WrapAtWordBoundaryOrAnywhere);
            layout.setTextOption(option);
            std::vector<QTextLine> lines;
            qreal y = 0;
            layout.beginLayout();
            for (auto line = layout.createLine(); line.isValid(); line = layout.createLine())
            {
                line.setLineWidth(area.width());
                line.setPosition(QPointF{0, y});
                y += line.height();
                lines.push_back(line);
            }
            layout.endLayout();
            if (lines.empty())
                return;

            std::size_t visible = 1;
            while (visible < lines.size() &&
                   lines[visible].position().y() + lines[visible].height() <= area.height())
                ++visible;

            painter.save();
            painter.setClipRect(area);
            const QPointF origin = area.topLeft();
            for (std::size_t index = 0; index + 1 < visible; ++index)
                lines[index].draw(&painter, origin);
            const auto& last = lines[visible - 1];
            if (visible == lines.size())
            {
                last.draw(&painter, origin);
            }
            else
            {
                const QFontMetrics metrics{font, painter.device()};
                const auto remainder = text.mid(last.textStart());
                const QRectF lastArea{origin + last.position(),
                                      QSizeF{static_cast<qreal>(area.width()), last.height()}};
                painter.drawText(lastArea, Qt::AlignLeft | Qt::AlignTop,
                                 metrics.elidedText(remainder, Qt::ElideRight, area.width()));
            }
            painter.restore();
        }

        [[nodiscard]] double relativeLuminance(const QColor& color)
        {
            const auto channel = [](const double value)
            {
                const auto normalized = value / 255.0;
                return normalized <= 0.04045 ? normalized / 12.92
                                             : std::pow((normalized + 0.055) / 1.055, 2.4);
            };
            return 0.2126 * channel(color.red()) + 0.7152 * channel(color.green()) +
                   0.0722 * channel(color.blue());
        }

        [[nodiscard]] double contrastRatio(const QColor& left, const QColor& right)
        {
            const auto lighter = std::max(relativeLuminance(left), relativeLuminance(right));
            const auto darker = std::min(relativeLuminance(left), relativeLuminance(right));
            return (lighter + 0.05) / (darker + 0.05);
        }

        [[nodiscard]] double selectionContrast(const QColor& candidate, const QColor& eventColor,
                                               const QColor& surfaceColor)
        {
            return std::min(contrastRatio(candidate, eventColor),
                            contrastRatio(candidate, surfaceColor));
        }

        [[nodiscard]] QColor selectionBorderColor(const QPalette& palette, const QColor& eventColor)
        {
            const auto surface = palette.color(QPalette::Active, QPalette::Base);
            const auto highlight = palette.color(QPalette::Active, QPalette::Highlight);
            constexpr auto minimumUsefulContrast = 1.5;
            if (selectionContrast(highlight, eventColor, surface) >= minimumUsefulContrast)
                return highlight;

            const std::array candidates{
                highlight,
                palette.color(QPalette::Active, QPalette::Text),
                palette.color(QPalette::Active, QPalette::HighlightedText),
            };
            return *std::ranges::max_element(
                candidates, {}, [&eventColor, &surface](const QColor& candidate)
                { return selectionContrast(candidate, eventColor, surface); });
        }

        class AccessibleCalendarEventButton final : public QAccessibleWidget
        {
          public:
            explicit AccessibleCalendarEventButton(CalendarEventButton* button)
                : QAccessibleWidget(button, QAccessible::Button)
            {
            }

            [[nodiscard]] QAccessible::State state() const override
            {
                auto result = QAccessibleWidget::state();
                const auto* button = eventButton();
                if (button == nullptr)
                    return result;
                result.focusable = button->focusPolicy() != Qt::NoFocus;
                result.focused = button->hasFocus();
                result.checkable = button->isCheckable();
                result.checked = button->isChecked();
                result.pressed = button->isDown();
                return result;
            }

            [[nodiscard]] QList<std::pair<QAccessibleInterface*, QAccessible::Relation>>
            relations(const QAccessible::Relation match = QAccessible::AllRelations) const override
            {
                auto result = QAccessibleWidget::relations(match);
                const auto* button = eventButton();
                if (button == nullptr || button->controlledWidget() == nullptr ||
                    !match.testFlag(QAccessible::Controller))
                    return result;
                if (auto* target =
                        QAccessible::queryAccessibleInterface(button->controlledWidget());
                    target != nullptr)
                    result.push_back({target, QAccessible::Controller});
                return result;
            }

            [[nodiscard]] QStringList actionNames() const override
            {
                return {QAccessibleActionInterface::pressAction()};
            }

            void doAction(const QString& actionName) override
            {
                if (actionName == QAccessibleActionInterface::pressAction())
                {
                    if (auto* button = eventButton(); button != nullptr && button->isEnabled())
                        button->click();
                }
            }

            [[nodiscard]] QStringList keyBindingsForAction(const QString& actionName) const override
            {
                Q_UNUSED(actionName);
                return {};
            }

          private:
            [[nodiscard]] CalendarEventButton* eventButton() const
            {
                return qobject_cast<CalendarEventButton*>(object());
            }
        };

        [[nodiscard]] QAccessibleInterface* calendarEventButtonFactory(const QString& key,
                                                                       QObject* object)
        {
            auto* button = accessibility::factoryObject<CalendarEventButton>(key, object);
            return button != nullptr ? new AccessibleCalendarEventButton(button) : nullptr;
        }

        void ensureAccessibilityFactoryInstalled()
        {
            static const bool installed = []
            {
                QAccessible::installFactory(calendarEventButtonFactory);
                return true;
            }();
            Q_UNUSED(installed);
        }
    } // namespace

    CalendarEventButton::CalendarEventButton(QWidget* parent) : QToolButton(parent)
    {
        ensureAccessibilityFactoryInstalled();
        setMinimumWidth(0);
    }

    void CalendarEventButton::setEventPresentation(QString visualText, QString accessibleText,
                                                   QColor color, const bool segmentBegins,
                                                   const bool segmentEnds)
    {
        m_fullText = std::move(visualText);
        m_color = std::move(color);
        m_segmentBegins = segmentBegins;
        m_segmentEnds = segmentEnds;
        setAccessibleName(std::move(accessibleText));
        applyPresentation();
    }

    void CalendarEventButton::setCalendarEventPresentation(
        const QString& title, const QDateTime& start, const QDateTime& end, const bool allDay,
        const bool recurring, const QDate& displayDate, QString accessibleText, QColor color)
    {
        const auto segment = monthEventSegment(title, start, end, allDay, displayDate);
        setEventPresentation(segment.label + (recurring ? QStringLiteral(" ↻") : QString{}),
                             std::move(accessibleText), std::move(color), segment.begins,
                             segment.ends);
    }

    void CalendarEventButton::setTextFlow(const CalendarEventTextFlow flow)
    {
        if (flow == m_textFlow)
            return;
        m_textFlow = flow;
        updateText();
        update();
    }

    CalendarEventTextFlow CalendarEventButton::textFlow() const
    {
        return m_textFlow;
    }

    void CalendarEventButton::setControlledWidget(QWidget* widget)
    {
        m_controlledWidget = widget;
    }

    QWidget* CalendarEventButton::controlledWidget() const
    {
        return m_controlledWidget;
    }

    void CalendarEventButton::contextMenuEvent(QContextMenuEvent* event)
    {
        if (event == nullptr)
            return;
        Q_EMIT contextMenuRequested(event->globalPos());
        event->accept();
    }

    void CalendarEventButton::paintEvent(QPaintEvent* event)
    {
        if (m_textFlow == CalendarEventTextFlow::SingleLine)
        {
            QToolButton::paintEvent(event);
            return;
        }
        // The style draws the event's panel; the label is laid out over the full height.
        QStylePainter painter{this};
        QStyleOptionToolButton option;
        initStyleOption(&option);
        option.text.clear();
        painter.drawComplexControl(QStyle::CC_ToolButton, option);
        painter.setPen(m_foreground);
        drawWrappedText(painter,
                        rect().adjusted(TextHorizontalInset, TextVerticalInset,
                                        -TextHorizontalInset, -TextVerticalInset),
                        m_fullText, font());
    }

    void CalendarEventButton::resizeEvent(QResizeEvent* event)
    {
        QToolButton::resizeEvent(event);
        updateText();
    }

    void CalendarEventButton::updateText()
    {
        // A wrapped button paints its own label, so its text stays whole for accessibility and
        // tests; a single-line button lets the style draw an elided copy.
        setText(m_textFlow == CalendarEventTextFlow::Wrapped
                    ? m_fullText
                    : fontMetrics().elidedText(m_fullText, Qt::ElideRight,
                                               std::max(0, width() - 2 * TextHorizontalInset)));
    }

    void CalendarEventButton::applyPresentation()
    {
        const auto color =
            m_color.isValid() ? m_color : palette().color(QPalette::Active, QPalette::Highlight);
        const auto text = palette().color(QPalette::Active, QPalette::Text);
        const auto base = palette().color(QPalette::Active, QPalette::Base);
        const auto foreground =
            contrastRatio(color, text) >= contrastRatio(color, base) ? text : base;
        m_foreground = foreground;
        const auto selectionBorder = selectionBorderColor(palette(), color);

        setAutoRaise(true);
        setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
        const auto leftRadius = m_segmentBegins ? QStringLiteral("3px") : QStringLiteral("0px");
        const auto rightRadius = m_segmentEnds ? QStringLiteral("3px") : QStringLiteral("0px");
        setStyleSheet(QStringLiteral("QToolButton { background: %1; color: %2; "
                                     "border-top-left-radius: %3; border-bottom-left-radius: %3; "
                                     "border-top-right-radius: %4; border-bottom-right-radius: %4; "
                                     "padding: 1px 4px; text-align: left; } "
                                     "QToolButton:checked { border: 2px solid %5; }")
                          .arg(color.name(QColor::HexArgb), foreground.name(QColor::HexArgb),
                               leftRadius, rightRadius, selectionBorder.name(QColor::HexArgb)));
        updateText();
    }
} // namespace javelin::gui::calendar
