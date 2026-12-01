#pragma once

#include <QColor>
#include <QPointer>
#include <QToolButton>

class QDate;
class QDateTime;
class QContextMenuEvent;
class QPaintEvent;
class QResizeEvent;
class QWidget;

namespace javelin::gui::calendar
{
    /// How an event button fits its label: one elided line for fixed-height rows, or wrapped
    /// over as many lines as the button's height allows for buttons sized by duration.
    enum class CalendarEventTextFlow
    {
        SingleLine,
        Wrapped,
    };

    class CalendarEventButton final : public QToolButton
    {
        Q_OBJECT

      public:
        explicit CalendarEventButton(QWidget* parent = nullptr);

        void setEventPresentation(QString visualText, QString accessibleText, QColor color,
                                  bool segmentBegins = true, bool segmentEnds = true);
        void setCalendarEventPresentation(const QString& title, const QDateTime& start,
                                          const QDateTime& end, bool allDay, bool recurring,
                                          const QDate& displayDate, QString accessibleText,
                                          QColor color);
        void setTextFlow(CalendarEventTextFlow flow);
        [[nodiscard]] CalendarEventTextFlow textFlow() const;
        void setControlledWidget(QWidget* widget);
        [[nodiscard]] QWidget* controlledWidget() const;

      Q_SIGNALS:
        void contextMenuRequested(QPoint globalPosition);

      protected:
        void contextMenuEvent(QContextMenuEvent* event) override;
        void paintEvent(QPaintEvent* event) override;
        void resizeEvent(QResizeEvent* event) override;

      private:
        void applyPresentation();
        void updateText();

        QString m_fullText;
        QColor m_color;
        QColor m_foreground;
        CalendarEventTextFlow m_textFlow = CalendarEventTextFlow::SingleLine;
        bool m_segmentBegins = true;
        bool m_segmentEnds = true;
        QPointer<QWidget> m_controlledWidget;
    };
} // namespace javelin::gui::calendar
