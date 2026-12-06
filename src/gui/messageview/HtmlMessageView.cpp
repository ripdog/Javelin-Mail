#include "gui/messageview/HtmlMessageView.h"

#include "gui/messageview/ExternalMessageLinkPolicy.h"
#include "jmap/render/InlineMessageUrl.h"

#include <KLocalizedString>

#include <QAction>
#include <QChildEvent>
#include <QColor>
#include <QContextMenuEvent>
#include <QFile>
#include <QGuiApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QMenu>
#include <QPalette>
#include <QPointer>
#include <QPrintDialog>
#include <QPrinter>
#include <QRegularExpression>
#include <QResource>
#include <QStackedLayout>
#include <QString>
#include <QStyleHints>
#include <QTimer>
#include <QVBoxLayout>
#include <QVariant>
#include <QWebEngineContextMenuRequest>
#include <QWebEngineFindTextResult>
#include <QWebEnginePage>
#include <QWebEngineScript>
#include <QWebEngineSettings>
#include <QWebEngineView>

#include <array>
#include <memory>
#include <utility>

static void initializeDarkReaderResource()
{
    Q_INIT_RESOURCE(javelin_darkreader);
}

namespace javelin::gui::messageview
{

    namespace
    {
        constexpr auto darkModeBootstrapId = "__javelin-dark-mode-bootstrap";

        [[nodiscard]] const QString& darkReaderSource()
        {
            static const QString source = []
            {
                QFile file{QStringLiteral(":/vendor/darkreader/darkreader.js")};
                if (!file.open(QIODevice::ReadOnly))
                {
                    return QString{};
                }
                return QString::fromUtf8(file.readAll());
            }();
            return source;
        }

        [[nodiscard]] QString darkModeBootstrapStyle(const DarkReaderThemeColors& colors)
        {
            return QStringLiteral("<style id=\"%1\">html,body,body :not(iframe){"
                                  "background-color:%2!important;border-color:%4!important;"
                                  "color:%3!important}html{color-scheme:dark!important}</style>")
                .arg(QLatin1StringView{darkModeBootstrapId}, colors.background, colors.text,
                     colors.border);
        }

        [[nodiscard]] QString darkReaderEnableScript(const DarkReaderThemeColors& colors)
        {
            return QStringLiteral(R"JS(
;(() => {
  if (!globalThis.DarkReader) return false;
  globalThis.DarkReader.enable({
    mode: 1,
    brightness: 100,
    contrast: 100,
    grayscale: 0,
    sepia: 0,
    darkSchemeBackgroundColor: "%1",
    darkSchemeTextColor: "%2",
    selectionColor: "%3",
    scrollbarColor: "%4",
    styleSystemControls: true,
    immediateModify: true,
  }, {
    invert: [],
    css: "",
    ignoreInlineStyle: [],
    ignoreImageAnalysis: ["*"],
    disableStyleSheetsProxy: true,
    disableCustomElementRegistryProxy: true,
    ignoreCSSUrl: [],
  });
  document.getElementById("%5")?.remove();
  return true;
})();
)JS")
                .arg(colors.background, colors.text, colors.selection, colors.scrollbar,
                     QLatin1StringView{darkModeBootstrapId});
        }

        [[nodiscard]] QString darkReaderInitialScript(const DarkReaderThemeColors& colors)
        {
            const auto cleanReservedMarkers = QStringLiteral(R"JS(
;(() => {
  document.querySelectorAll('meta[name="darkreader"],meta[name="darkreader-lock"]')
    .forEach((element) => element.remove());
  document.querySelectorAll(".darkreader")
    .forEach((element) => element.classList.remove("darkreader"));
  document.querySelectorAll("*").forEach((element) => {
    for (const attribute of Array.from(element.attributes)) {
      if (attribute.name.startsWith("data-darkreader-")) {
        element.removeAttribute(attribute.name);
      }
    }
  });
})();
)JS");
            return cleanReservedMarkers + darkReaderSource() + darkReaderEnableScript(colors);
        }

        class ExternalNavigationPage final : public QWebEnginePage
        {
          public:
            explicit ExternalNavigationPage(std::function<void(const QUrl&)> activateLink,
                                            QObject* parent)
                : QWebEnginePage(parent), m_activateLink(std::move(activateLink))
            {
            }

          protected:
            bool acceptNavigationRequest(const QUrl& url, NavigationType, bool) override
            {
                if (messageLinkAction(url) != MessageLinkAction::Reject)
                    m_activateLink(url);
                deleteLater();
                return false;
            }

          private:
            std::function<void(const QUrl&)> m_activateLink;
        };

        class MessageWebEnginePage final : public QWebEnginePage
        {
          public:
            explicit MessageWebEnginePage(std::function<void(const QUrl&)> activateLink,
                                          QObject* parent)
                : QWebEnginePage(parent), m_activateLink(std::move(activateLink))
            {
            }

          protected:
            QWebEnginePage* createWindow(WebWindowType) override
            {
                return new ExternalNavigationPage(m_activateLink, this);
            }

            bool acceptNavigationRequest(const QUrl& url, NavigationType type,
                                         bool isMainFrame) override
            {
                if (type == QWebEnginePage::NavigationTypeLinkClicked && isMainFrame)
                {
                    if (messageLinkAction(url) != MessageLinkAction::Reject)
                        m_activateLink(url);
                    return false;
                }
                return QWebEnginePage::acceptNavigationRequest(url, type, isMainFrame);
            }

          private:
            std::function<void(const QUrl&)> m_activateLink;
        };

        class FilteredWebEngineView final : public QWebEngineView
        {
          public:
            explicit FilteredWebEngineView(std::function<void()> viewSourceAction,
                                           std::function<void()> toggleDarkModeAction,
                                           std::function<bool()> darkModeEnabled,
                                           std::function<void()> findAction,
                                           std::function<void()> zoomInAction,
                                           std::function<void()> zoomOutAction,
                                           std::function<void()> resetZoomAction,
                                           std::function<void()> printAction, QWidget* parent)
                : QWebEngineView(parent), m_viewSourceAction(std::move(viewSourceAction)),
                  m_toggleDarkModeAction(std::move(toggleDarkModeAction)),
                  m_darkModeEnabled(std::move(darkModeEnabled)),
                  m_findAction(std::move(findAction)), m_zoomInAction(std::move(zoomInAction)),
                  m_zoomOutAction(std::move(zoomOutAction)),
                  m_resetZoomAction(std::move(resetZoomAction)),
                  m_printAction(std::move(printAction))
            {
            }

          protected:
            void contextMenuEvent(QContextMenuEvent* event) override
            {
                const QPointer<QWebEngineContextMenuRequest> request = lastContextMenuRequest();
                if (request.isNull())
                {
                    return;
                }

                QMenu menu(this);

                if (request->editFlags().testFlag(QWebEngineContextMenuRequest::CanCopy))
                {
                    QAction* copyAction = pageAction(QWebEnginePage::Copy);
                    if (copyAction != nullptr)
                    {
                        menu.addAction(copyAction);
                    }
                }

                if (request->mediaType() == QWebEngineContextMenuRequest::MediaTypeImage)
                {
                    QAction* copyImageAction = pageAction(QWebEnginePage::CopyImageToClipboard);
                    QAction* saveImageAction = pageAction(QWebEnginePage::DownloadImageToDisk);
                    if (copyImageAction != nullptr)
                    {
                        menu.addAction(copyImageAction);
                    }
                    if (saveImageAction != nullptr)
                    {
                        menu.addAction(saveImageAction);
                    }
                }

                if (request->linkUrl().isValid())
                {
                    QAction* copyLinkAction = pageAction(QWebEnginePage::CopyLinkToClipboard);
                    if (copyLinkAction != nullptr)
                    {
                        menu.addAction(copyLinkAction);
                    }
                }

                if (!menu.actions().isEmpty())
                {
                    menu.addSeparator();
                }
                auto* findAction = menu.addAction(QIcon::fromTheme(QStringLiteral("edit-find")),
                                                  i18nc("@action", "Find in Message…"));
                menu.addSeparator();
                auto* zoomInAction =
                    menu.addAction(QIcon::fromTheme(QStringLiteral("zoom-in")), i18n("Zoom In"));
                auto* zoomOutAction =
                    menu.addAction(QIcon::fromTheme(QStringLiteral("zoom-out")), i18n("Zoom Out"));
                auto* resetZoomAction = menu.addAction(
                    QIcon::fromTheme(QStringLiteral("zoom-original")), i18n("Actual Size"));
                menu.addSeparator();
                auto* printAction =
                    menu.addAction(QIcon::fromTheme(QStringLiteral("document-print")),
                                   i18nc("@action", "Print Message…"));
                menu.addSeparator();
                auto* sourceAction = menu.addAction(i18n("View Source"));
                auto* appearanceAction = menu.addAction(m_darkModeEnabled && m_darkModeEnabled()
                                                            ? i18n("Use Original Colours")
                                                            : i18n("Use Dark Appearance"));

                const QAction* chosen = menu.exec(event->globalPos());
                if (chosen == findAction && m_findAction)
                {
                    m_findAction();
                }
                else if (chosen == zoomInAction && m_zoomInAction)
                {
                    m_zoomInAction();
                }
                else if (chosen == zoomOutAction && m_zoomOutAction)
                {
                    m_zoomOutAction();
                }
                else if (chosen == resetZoomAction && m_resetZoomAction)
                {
                    m_resetZoomAction();
                }
                else if (chosen == printAction && m_printAction)
                {
                    m_printAction();
                }
                else if (chosen == sourceAction && m_viewSourceAction)
                {
                    m_viewSourceAction();
                }
                else if (chosen == appearanceAction && m_toggleDarkModeAction)
                {
                    m_toggleDarkModeAction();
                }
            }

          private:
            std::function<void()> m_viewSourceAction;
            std::function<void()> m_toggleDarkModeAction;
            std::function<bool()> m_darkModeEnabled;
            std::function<void()> m_findAction;
            std::function<void()> m_zoomInAction;
            std::function<void()> m_zoomOutAction;
            std::function<void()> m_resetZoomAction;
            std::function<void()> m_printAction;
        };

    } // namespace

    HtmlMessageView::HtmlMessageView(QWidget* parent)
        : HtmlMessageView(MessageAppearanceSettings{}, parent)
    {
    }

    HtmlMessageView::HtmlMessageView(MessageAppearanceSettings appearanceSettings, QWidget* parent)
        : QWidget(parent), m_appearanceSettings(appearanceSettings)
    {
        initializeDarkReaderResource();
        auto* layout = new QVBoxLayout(this);
        layout->setContentsMargins(0, 0, 0, 0);

        auto* renderSurface = new QWidget(this);
        auto* renderLayout = new QStackedLayout(renderSurface);
        renderLayout->setContentsMargins(0, 0, 0, 0);
        renderLayout->setStackingMode(QStackedLayout::StackAll);
        m_view = new FilteredWebEngineView(
            [this] { Q_EMIT viewSourceRequested(); },
            [this] { toggleDarkModeForCurrentDocument(); }, [this] { return shouldUseDarkMode(); },
            [this] { Q_EMIT findRequested(); }, [this] { Q_EMIT zoomInRequested(); },
            [this] { Q_EMIT zoomOutRequested(); }, [this] { Q_EMIT resetZoomRequested(); },
            [this] { Q_EMIT printRequested(); }, renderSurface);
        m_view->setPage(new MessageWebEnginePage([this](const QUrl& url)
                                                 { Q_EMIT linkActivated(url); }, m_view));
        renderLayout->addWidget(m_view);
        m_loadingCover = new QWidget(renderSurface);
        m_loadingCover->setAttribute(Qt::WA_TransparentForMouseEvents);
        m_loadingCover->setAutoFillBackground(true);
        m_loadingCover->hide();
        renderLayout->addWidget(m_loadingCover);
        installRenderEventFilter(m_view);
        connect(m_view->page(), &QWebEnginePage::linkHovered, this,
                [this](const QString& url) { Q_EMIT hoveredLinkChanged(url); });
        connect(m_view->page(), &QWebEnginePage::titleChanged, this,
                [this](const QString& title)
                {
                    if (m_expectedReadyTitle.isEmpty() || title != m_expectedReadyTitle)
                    {
                        return;
                    }

                    m_expectedReadyTitle.clear();
                    m_waitingForSurfacePaint = true;
                });
        auto* settings = m_view->settings();
        settings->setAttribute(QWebEngineSettings::JavascriptEnabled, true);
        settings->setAttribute(QWebEngineSettings::LocalContentCanAccessFileUrls, false);
        settings->setAttribute(QWebEngineSettings::LocalContentCanAccessRemoteUrls, false);
        settings->setAttribute(QWebEngineSettings::ErrorPageEnabled, false);
        settings->setAttribute(QWebEngineSettings::PluginsEnabled, false);
        settings->setAttribute(QWebEngineSettings::PlaybackRequiresUserGesture, true);
        connect(QGuiApplication::styleHints(), &QStyleHints::colorSchemeChanged, this,
                [this] { schedulePaletteRefresh(); });
        updatePageBackground();
        layout->addWidget(renderSurface);
    }

    HtmlMessageView::~HtmlMessageView()
    {
        // Destroying the page answers its pending JavaScript callbacks. Do it here, while this is
        // still an HtmlMessageView their guards can name, rather than among the child widgets.
        m_destroying = true;
        auto* page = m_view->page();
        m_view->setPage(nullptr);
        delete page;
    }

    HtmlMessageView* HtmlMessageView::liveView(const QPointer<HtmlMessageView>& guard)
    {
        auto* view = guard.data();
        return view != nullptr && !view->m_destroying ? view : nullptr;
    }

    void HtmlMessageView::setDocumentHtml(const std::string_view html,
                                          const std::string_view documentId)
    {
        m_remoteContentEnabled = false;
        m_darkModeOverride.reset();
        m_darkReaderLoaded = false;
        m_expectedDocumentId =
            QString::fromUtf8(documentId.data(), static_cast<qsizetype>(documentId.size()));
        m_expectedDocumentUrl = QUrl(
            QStringLiteral("%1://message/").arg(javelin::jmap::render::inlineMessageUrlScheme()));
        m_expectedDocumentUrl.setFragment(QStringLiteral("%1:%2").arg(
            m_expectedDocumentId,
            QString::number(static_cast<qulonglong>(++m_documentGeneration))));
        m_expectedReadyTitle = QStringLiteral("__javelin_render_ready_%1")
                                   .arg(static_cast<qulonglong>(m_documentGeneration));
        m_renderTimer.restart();
        m_readyPaintCount = 0;
        m_tracePaints = true;
        m_waitingForSurfacePaint = false;
        m_documentReadyAccepted = false;
        updateLoadingCover(true);

        auto documentHtml = QString::fromUtf8(html.data(), static_cast<qsizetype>(html.size()));
        const auto generationMarker =
            QStringLiteral("<meta name=\"javelin-document-generation\" content=\"%1\">")
                .arg(static_cast<qulonglong>(m_documentGeneration));
        const QRegularExpression headElement{QStringLiteral("<head\\b[^>]*>"),
                                             QRegularExpression::CaseInsensitiveOption};
        const auto headMatch = headElement.match(documentHtml);
        if (headMatch.hasMatch())
        {
            documentHtml.insert(headMatch.capturedEnd(), generationMarker);
        }
        else
        {
            documentHtml.prepend(generationMarker);
        }

        if (shouldUseDarkMode())
        {
            const auto colors = darkReaderThemeColors(palette());
            const QRegularExpression closingHead{QStringLiteral("</head\\s*>"),
                                                 QRegularExpression::CaseInsensitiveOption};
            const auto closingHeadMatch = closingHead.match(documentHtml);
            if (closingHeadMatch.hasMatch())
            {
                documentHtml.insert(closingHeadMatch.capturedStart(),
                                    darkModeBootstrapStyle(colors));
            }
            else
            {
                documentHtml.prepend(darkModeBootstrapStyle(colors));
            }
        }

        updatePageBackground();
        m_view->setHtml(documentHtml, m_expectedDocumentUrl);
        const auto generation = m_documentGeneration;
        QTimer::singleShot(0, this, [this, generation] { probeDocumentReady(generation); });
    }

    void HtmlMessageView::clearDocument()
    {
        m_remoteContentEnabled = false;
        m_darkModeOverride.reset();
        m_darkReaderLoaded = false;
        ++m_documentGeneration;
        m_expectedDocumentId.clear();
        m_expectedDocumentUrl = {};
        m_expectedReadyTitle.clear();
        m_tracePaints = false;
        m_waitingForSurfacePaint = false;
        m_documentReadyAccepted = false;
        m_loadingCover->hide();
        updatePageBackground();
        m_view->setUrl(QUrl{QStringLiteral("about:blank")});
    }

    void HtmlMessageView::findText(
        const QString& text, const bool backwards,
        std::function<void(const int activeMatch, const int matchCount)> callback)
    {
        QWebEnginePage::FindFlags flags;
        if (backwards)
        {
            flags.setFlag(QWebEnginePage::FindBackward);
        }
        m_view->findText(text, flags,
                         [callback = std::move(callback)](const QWebEngineFindTextResult& result)
                         {
                             if (callback)
                             {
                                 callback(result.activeMatch(), result.numberOfMatches());
                             }
                         });
    }

    void HtmlMessageView::clearFindHighlights()
    {
        m_view->findText(QString{});
    }

    void HtmlMessageView::setZoomFactor(const qreal factor)
    {
        m_view->setZoomFactor(factor);
    }

    void HtmlMessageView::printDocument(const QString& documentName)
    {
        auto printer = std::make_shared<QPrinter>(QPrinter::HighResolution);
        printer->setDocName(documentName);
        QPrintDialog dialog(printer.get(), this);
        if (dialog.exec() != QDialog::Accepted)
        {
            return;
        }

        connect(
            m_view, &QWebEngineView::printFinished, this,
            [printer](const bool success) { Q_UNUSED(success); }, Qt::SingleShotConnection);
        m_view->print(printer.get());
    }

    void HtmlMessageView::setRemoteContentEnabled(const bool enabled)
    {
        m_remoteContentEnabled = enabled;
        m_view->settings()->setAttribute(QWebEngineSettings::LocalContentCanAccessRemoteUrls,
                                         enabled);
        applyRemoteContentPolicy();
    }

    bool HtmlMessageView::remoteContentEnabled() const
    {
        return m_remoteContentEnabled;
    }

    void HtmlMessageView::setAppearanceSettings(MessageAppearanceSettings appearanceSettings)
    {
        m_appearanceSettings = appearanceSettings;
        m_darkModeOverride.reset();
        updatePageBackground();
        applyDarkModePolicy();
    }

    bool HtmlMessageView::shouldUseDarkMode() const
    {
        if (m_darkModeOverride.has_value())
        {
            return *m_darkModeOverride;
        }

        const auto baseColor = palette().color(QPalette::Active, QPalette::Base);
        return shouldUseDarkMessageColors(m_appearanceSettings.colorMode,
                                          QGuiApplication::styleHints()->colorScheme(),
                                          baseColor.lightness() < 128);
    }

    void HtmlMessageView::toggleDarkModeForCurrentDocument()
    {
        m_darkModeOverride = !shouldUseDarkMode();
        updatePageBackground();
        applyDarkModePolicy();
    }

    void HtmlMessageView::schedulePaletteRefresh()
    {
        if (m_paletteRefreshPending)
        {
            return;
        }

        m_paletteRefreshPending = true;
        QTimer::singleShot(0, this,
                           [this]
                           {
                               m_paletteRefreshPending = false;
                               updateLoadingCover(false);
                               applyDarkModePolicy();
                           });
    }

    void HtmlMessageView::updatePageBackground()
    {
        const auto background = darkReaderThemeColors(palette()).background;
        m_view->page()->setBackgroundColor(shouldUseDarkMode()
                                               ? QColor{background}
                                               : palette().color(QPalette::Active, QPalette::Base));
    }

    void HtmlMessageView::updateLoadingCover(const bool revealForLoad)
    {
        auto coverPalette = m_loadingCover->palette();
        const auto background = darkReaderThemeColors(palette()).background;
        coverPalette.setColor(QPalette::Window,
                              shouldUseDarkMode()
                                  ? QColor{background}
                                  : palette().color(QPalette::Active, QPalette::Base));
        m_loadingCover->setPalette(coverPalette);
        if (revealForLoad || !shouldUseDarkMode())
        {
            m_loadingCover->setVisible(shouldUseDarkMode());
        }
        if (m_loadingCover->isVisible())
        {
            m_loadingCover->raise();
        }
    }

    void HtmlMessageView::changeEvent(QEvent* event)
    {
        QWidget::changeEvent(event);
        if (event->type() != QEvent::PaletteChange &&
            event->type() != QEvent::ApplicationPaletteChange)
        {
            return;
        }

        schedulePaletteRefresh();
    }

    void
    HtmlMessageView::collectTranslationChunks(std::function<void(QVector<QStringList>)> callback)
    {
        m_view->page()->runJavaScript(QStringLiteral(R"JS(
(() => {
  window.__javelinTranslation = window.__javelinTranslation || {
    translated: false,
    nodesToRestore: [],
    chunks: [],
    activeToken: 0,
  };
  const state = window.__javelinTranslation;

  const skippedElementNames = new Set([
    'SCRIPT', 'STYLE', 'NOSCRIPT', 'TEMPLATE', 'CODE',
    'TEXTAREA', 'INPUT', 'SELECT', 'OPTION',
  ]);

  function isPlainTextMessageElement(element) {
    if (!element || element.nodeType !== Node.ELEMENT_NODE) return false;
    if (element.closest('.moz-text-plain')) return true;
    const body = document.body;
    if (!body) return false;
    const bodyChildren = Array.from(body.children).filter((child) => child.nodeName !== 'BR');
    return bodyChildren.length === 1 && bodyChildren[0] === element;
  }

  function shouldSkipElement(element) {
    if (!element || element.nodeType !== Node.ELEMENT_NODE) return false;
    if (skippedElementNames.has(element.nodeName)) return true;
    if (element.nodeName === 'PRE' && !isPlainTextMessageElement(element)) return true;
    if (element.closest("[translate='no'], .notranslate")) return true;
    return false;
  }

  function collectTextNodes(root) {
    const nodes = [];
    const walker = document.createTreeWalker(root, NodeFilter.SHOW_TEXT, {
      acceptNode(node) {
        if (!node.textContent || !node.textContent.trim()) return NodeFilter.FILTER_REJECT;
        if (shouldSkipElement(node.parentElement)) return NodeFilter.FILTER_REJECT;
        return NodeFilter.FILTER_ACCEPT;
      },
    });
    while (walker.nextNode()) nodes.push(walker.currentNode);
    return nodes;
  }

  function chunkNodes(nodes) {
    const chunks = [];
    let chunk = [];
    let size = 0;
    for (const node of nodes) {
      const length = node.textContent.length;
      if (chunk.length > 0 && size + length > 1200) {
        chunks.push(chunk);
        chunk = [];
        size = 0;
      }
      chunk.push(node);
      size += length;
    }
    if (chunk.length > 0) chunks.push(chunk);
    return chunks;
  }

  for (const item of state.nodesToRestore) {
    if (item.node) item.node.textContent = item.originalText;
  }
  state.nodesToRestore = [];
  state.translated = false;
  state.activeToken++;
  document.documentElement.removeAttribute('data-javelin-translation-state');

  state.chunks = chunkNodes(collectTextNodes(document.body || document.documentElement));
  return state.chunks.map((chunk) => chunk.map((node) => node.textContent));
})();
)JS"),
                                      [callback = std::move(callback)](const QVariant& result)
                                      {
                                          QVector<QStringList> chunks;
                                          const auto chunkValues = result.toList();
                                          chunks.reserve(chunkValues.size());
                                          for (const auto& chunkValue : chunkValues)
                                          {
                                              QStringList texts;
                                              const auto textValues = chunkValue.toList();
                                              texts.reserve(textValues.size());
                                              for (const auto& textValue : textValues)
                                              {
                                                  texts.push_back(textValue.toString());
                                              }
                                              chunks.push_back(std::move(texts));
                                          }
                                          callback(std::move(chunks));
                                      });
    }

    void HtmlMessageView::applyTranslationChunks(const QVector<QStringList>& translatedChunks)
    {
        QJsonArray chunks;
        for (const auto& translatedChunk : translatedChunks)
        {
            QJsonArray chunk;
            for (const auto& text : translatedChunk)
            {
                chunk.push_back(text);
            }
            chunks.push_back(chunk);
        }

        const auto json = QString::fromUtf8(QJsonDocument{chunks}.toJson(QJsonDocument::Compact));
        m_view->page()->runJavaScript(QStringLiteral(R"JS(
((translatedChunks) => {
  const state = window.__javelinTranslation;
  if (!state || !state.chunks) return false;
  state.translated = true;
  document.documentElement.setAttribute('data-javelin-translation-state', 'translated');
  for (let i = 0; i < state.chunks.length; i++) {
    for (let j = 0; j < state.chunks[i].length; j++) {
      const node = state.chunks[i][j];
      const translated = translatedChunks[i] && translatedChunks[i][j];
      if (!node || translated === undefined || translated === null) continue;
      state.nodesToRestore.push({ node, originalText: node.textContent });
      node.textContent = translated;
    }
  }
  return true;
})(%1);
)JS")
                                          .arg(json));
    }

    void HtmlMessageView::restoreOriginalText()
    {
        m_view->page()->runJavaScript(QStringLiteral(R"JS(
(() => {
  const state = window.__javelinTranslation;
  if (!state) return false;
  state.activeToken++;
  for (const item of state.nodesToRestore || []) {
    if (item.node) item.node.textContent = item.originalText;
  }
  state.nodesToRestore = [];
  state.translated = false;
  document.documentElement.removeAttribute('data-javelin-translation-state');
  return true;
})();
)JS"));
    }

    void HtmlMessageView::applyRemoteContentPolicy(std::function<void()> callback)
    {
        m_view->settings()->setAttribute(QWebEngineSettings::LocalContentCanAccessRemoteUrls,
                                         m_remoteContentEnabled);
        m_view->page()->runJavaScript(
            QStringLiteral(
                R"JS(
(() => {
  const enabled = %1;
  document.querySelectorAll('[data-javelin-blocked-src]').forEach((element) => {
    const attr = element.getAttribute('data-javelin-remote-attr') || 'src';
    const blocked = element.getAttribute('data-javelin-blocked-src');
    if (!blocked) {
      return;
    }
    element.setAttribute(attr, enabled ? blocked : 'about:blank');
  });
  document.querySelectorAll('[data-javelin-blocked-style]').forEach((element) => {
    const enabledStyle = element.getAttribute('data-javelin-blocked-style');
    const disabledStyle = element.getAttribute('data-javelin-disabled-style') || '';
    if (!enabledStyle) {
      return;
    }
    element.setAttribute('style', enabled ? enabledStyle : disabledStyle);
  });
})();
)JS")
                .arg(m_remoteContentEnabled ? QStringLiteral("true") : QStringLiteral("false")),
            [callback = std::move(callback)](const QVariant&)
            {
                if (callback)
                {
                    callback();
                }
            });
    }

    void HtmlMessageView::applyDarkModePolicy(std::function<void()> callback)
    {
        updatePageBackground();
        if (!m_documentReadyAccepted)
        {
            if (callback)
            {
                callback();
            }
            return;
        }

        const auto generation = m_documentGeneration;
        const QPointer<HtmlMessageView> guard{this};
        if (!shouldUseDarkMode())
        {
            if (!m_darkReaderLoaded)
            {
                m_view->page()->runJavaScript(
                    QStringLiteral("document.getElementById(\"%1\")?.remove();")
                        .arg(QLatin1StringView{darkModeBootstrapId}),
                    QWebEngineScript::ApplicationWorld,
                    [callback = std::move(callback)](const QVariant&)
                    {
                        if (callback)
                        {
                            callback();
                        }
                    });
                return;
            }

            m_view->page()->runJavaScript(QStringLiteral(R"JS(
(() => {
  globalThis.DarkReader?.disable();
  document.getElementById("%1")?.remove();
  return true;
})();
)JS")
                                              .arg(QLatin1StringView{darkModeBootstrapId}),
                                          QWebEngineScript::ApplicationWorld,
                                          [callback = std::move(callback)](const QVariant&)
                                          {
                                              if (callback)
                                              {
                                                  callback();
                                              }
                                          });
            return;
        }

        const auto& source = darkReaderSource();
        if (source.isEmpty())
        {
            if (callback)
            {
                callback();
            }
            return;
        }

        const auto colors = darkReaderThemeColors(palette());
        const auto script =
            m_darkReaderLoaded ? darkReaderEnableScript(colors) : darkReaderInitialScript(colors);
        m_view->page()->runJavaScript(
            script, QWebEngineScript::ApplicationWorld,
            [guard, generation, callback = std::move(callback)](const QVariant& result)
            {
                if (auto* view = liveView(guard);
                    view != nullptr && view->m_documentGeneration == generation)
                {
                    view->m_darkReaderLoaded = result.toBool();
                }
                if (callback)
                {
                    callback();
                }
            });
    }

    void HtmlMessageView::probeDocumentReady(const std::uint64_t generation)
    {
        if (generation != m_documentGeneration || m_documentReadyAccepted)
        {
            return;
        }

        const QPointer<HtmlMessageView> guard{this};
        m_view->page()->runJavaScript(
            QStringLiteral(
                R"JS(
(() => {
  const marker = document.querySelector('meta[name="javelin-document-generation"]');
  return `${marker ? marker.content : ''}:${document.readyState}`;
})();
)JS"),
            [guard, generation](const QVariant& result)
            {
                auto* view = liveView(guard);
                if (view == nullptr || generation != view->m_documentGeneration ||
                    view->m_documentReadyAccepted)
                {
                    return;
                }

                const auto expected =
                    QStringLiteral("%1:complete").arg(static_cast<qulonglong>(generation));
                if (result.toString() == expected)
                {
                    view->m_documentReadyAccepted = true;
                    const auto documentUrl = view->m_expectedDocumentUrl;
                    const auto readyTitle = view->m_expectedReadyTitle;
                    view->applyRemoteContentPolicy(
                        [guard, documentUrl, readyTitle]
                        {
                            if (auto* activeView = liveView(guard))
                            {
                                activeView->applyDarkModePolicy(
                                    [guard, documentUrl, readyTitle]
                                    {
                                        if (auto* themedView = liveView(guard))
                                        {
                                            themedView->awaitRenderedDocument(documentUrl,
                                                                              readyTitle);
                                        }
                                    });
                            }
                        });
                    return;
                }

                if (view->m_renderTimer.elapsed() >= 30000)
                {
                    view->m_loadingCover->hide();
                    return;
                }

                QTimer::singleShot(25, view,
                                   [guard, generation]
                                   {
                                       if (auto* activeView = liveView(guard))
                                       {
                                           activeView->probeDocumentReady(generation);
                                       }
                                   });
            });
    }

    void HtmlMessageView::awaitRenderedDocument(const QUrl& documentUrl, const QString& readyTitle)
    {
        if (documentUrl != m_expectedDocumentUrl || readyTitle != m_expectedReadyTitle)
        {
            return;
        }

        // Crossing two animation frames gives Chromium an opportunity to submit the replacement
        // document. The first internal render-widget paint after that milestone can still contain
        // the previous framebuffer, so documentLoaded waits through two such paints.
        m_view->page()->runJavaScript(QStringLiteral(
                                          R"JS(
(() => {
  const readyTitle = "%1";
  requestAnimationFrame(() => {
    requestAnimationFrame(() => {
      document.title = readyTitle;
    });
  });
})();
)JS")
                                          .arg(readyTitle));
    }

    bool HtmlMessageView::eventFilter(QObject* watched, QEvent* event)
    {
        if (event->type() == QEvent::ChildAdded)
        {
            const auto* childEvent = static_cast<QChildEvent*>(event);
            if (childEvent->child() != nullptr)
            {
                installRenderEventFilter(childEvent->child());
            }
        }
        else if (event->type() == QEvent::Paint)
        {
            recordViewPaint(watched);
        }

        return QWidget::eventFilter(watched, event);
    }

    void HtmlMessageView::installRenderEventFilter(QObject* object)
    {
        auto* widget = qobject_cast<QWidget*>(object);
        if (widget == nullptr)
        {
            return;
        }

        widget->installEventFilter(this);
        const auto children = widget->children();
        for (QObject* child : children)
        {
            installRenderEventFilter(child);
        }
    }

    void HtmlMessageView::recordViewPaint(QObject* paintedObject)
    {
        if (!m_tracePaints)
        {
            return;
        }

        const bool readyWasReported = m_expectedReadyTitle.isEmpty();
        const bool isRenderSurface = paintedObject->inherits("QQuickWidget");
        if (readyWasReported && isRenderSurface)
        {
            ++m_readyPaintCount;
        }

        if (m_waitingForSurfacePaint && isRenderSurface && m_readyPaintCount >= 2)
        {
            m_waitingForSurfacePaint = false;
            const auto generation = m_documentGeneration;
            const auto documentId = m_expectedDocumentId;
            const auto documentUrl = m_expectedDocumentUrl;
            QMetaObject::invokeMethod(
                this,
                [this, generation, documentId, documentUrl]
                {
                    if (generation != m_documentGeneration || documentId != m_expectedDocumentId ||
                        documentUrl != m_expectedDocumentUrl)
                    {
                        return;
                    }

                    m_loadingCover->hide();
                    Q_EMIT documentLoaded(documentId);
                },
                Qt::QueuedConnection);
        }
        else if (m_waitingForSurfacePaint && isRenderSurface && m_readyPaintCount == 1)
        {
            const auto generation = m_documentGeneration;
            const QPointer<QWidget> renderWidget{qobject_cast<QWidget*>(paintedObject)};
            QMetaObject::invokeMethod(
                this,
                [this, generation, renderWidget]
                {
                    if (generation != m_documentGeneration || !m_waitingForSurfacePaint ||
                        renderWidget.isNull())
                    {
                        return;
                    }

                    renderWidget->update();
                },
                Qt::QueuedConnection);
        }

        if (m_readyPaintCount >= 3)
        {
            m_tracePaints = false;
        }
    }

} // namespace javelin::gui::messageview
