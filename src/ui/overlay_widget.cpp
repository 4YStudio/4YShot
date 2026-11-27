#include "overlay_widget.h"
#include <QPainter>
#include <QPaintEvent>
#include <QMouseEvent>
#include <QWheelEvent>
#include <QKeyEvent>
#include <QGuiApplication>
#include <QClipboard>
#include <QFileDialog>
#include <QDateTime>
#include <QStandardPaths>
#include <QFontMetrics>
#include <algorithm>
#include <unordered_set>
#include <limits>
#include "ocr_dialog.h"
#include <QtGlobal>
#include "../pin/pin_window.h"

static bool ocrOverlayDbg()
{
    static const bool on = qEnvironmentVariableIsSet("FOURYSHOT_OCR_DEBUG");
    return on;
}
#include "../core/app.h"
#include "../core/clipboard_util.h"

namespace fouryshot::ui {

namespace {

QRect annotationHandleRect(const QRect& frame, HandlePosition pos, int size = 8)
{
    if (pos == HandlePosition::None) return QRect();
    const int half = size / 2;
    QPoint center = frame.center();
    switch (pos) {
    case HandlePosition::TopLeft:     center = frame.topLeft(); break;
    case HandlePosition::Top:         center = QPoint(frame.center().x(), frame.top()); break;
    case HandlePosition::TopRight:    center = frame.topRight(); break;
    case HandlePosition::Right:       center = QPoint(frame.right(), frame.center().y()); break;
    case HandlePosition::BottomRight: center = frame.bottomRight(); break;
    case HandlePosition::Bottom:      center = QPoint(frame.center().x(), frame.bottom()); break;
    case HandlePosition::BottomLeft:  center = frame.bottomLeft(); break;
    case HandlePosition::Left:        center = QPoint(frame.left(), frame.center().y()); break;
    case HandlePosition::None:        break;
    }
    return QRect(center.x() - half, center.y() - half, size, size);
}

QRect resizedAnnotationRect(const QRect& base, HandlePosition handle, const QPoint& pos)
{
    QRect r = base;
    switch (handle) {
    case HandlePosition::TopLeft:     r.setTopLeft(pos); break;
    case HandlePosition::Top:         r.setTop(pos.y()); break;
    case HandlePosition::TopRight:    r.setTopRight(pos); break;
    case HandlePosition::Right:       r.setRight(pos.x()); break;
    case HandlePosition::BottomRight: r.setBottomRight(pos); break;
    case HandlePosition::Bottom:      r.setBottom(pos.y()); break;
    case HandlePosition::BottomLeft:  r.setBottomLeft(pos); break;
    case HandlePosition::Left:        r.setLeft(pos.x()); break;
    case HandlePosition::None:        break;
    }
    return r.normalized();
}

} // namespace

OverlayWidget::OverlayWidget(
    const platform::ScreenTarget& target,
    const QRect& desktopGeometry,
    const QPixmap& fullDesktopPixmap,
    std::shared_ptr<QImage> fullDesktopImage,
    std::shared_ptr<SelectionModel> selectionModel,
    std::shared_ptr<annotation::AnnotationEngine> annotationEngine,
    std::vector<QRect> smartSeeds,
    QWidget* parent
) : QWidget(parent, Qt::FramelessWindowHint | Qt::WindowStaysOnTopHint | Qt::Tool),
    m_target(target),
    m_desktopGeometry(desktopGeometry),
    m_smartSeeds(std::move(smartSeeds)),
    m_fullDesktopPixmap(fullDesktopPixmap),
    m_fullDesktopImage(fullDesktopImage),
    m_selectionModel(selectionModel),
    m_annotationEngine(annotationEngine) {

    setAttribute(Qt::WA_DeleteOnClose);
    setAttribute(Qt::WA_TranslucentBackground);
    setMouseTracking(true);
    setFocusPolicy(Qt::StrongFocus);

    if (m_target.screen) {
        setScreen(m_target.screen);
    }
    setGeometry(m_target.logicalGeometry);

    // Pre-slice screen background with exact DPR for 1:1 hardware blit
    if (!m_fullDesktopPixmap.isNull()) {
        QRect srcRect(
            std::round((m_target.logicalGeometry.x() - m_desktopGeometry.x()) * m_target.dpr),
            std::round((m_target.logicalGeometry.y() - m_desktopGeometry.y()) * m_target.dpr),
            std::round(m_target.logicalGeometry.width() * m_target.dpr),
            std::round(m_target.logicalGeometry.height() * m_target.dpr)
        );
        m_screenPixmap = m_fullDesktopPixmap.copy(srcRect);
        m_screenPixmap.setDevicePixelRatio(m_target.dpr);
    }

    // Magnifier
    m_magnifier = new Magnifier(this);
    m_magnifier->hide();

    // Toolbar
    m_toolbar = new Toolbar(this);
    m_toolbar->hide();

    // 智能选区：后台分析候选（babry 移植）
    startSmartDetect();

    // In-place Text Editor
    m_textEditor = new QLineEdit(this);
    m_textEditor->setStyleSheet("background-color: #24242a; color: #ffffff; border: 2px solid #1677ff; border-radius: 4px; padding: 4px 8px; font-size: 16px; font-weight: bold;");
    m_textEditor->setPlaceholderText("输入文本，按回车提交...");
    m_textEditor->hide();
    m_textEditor->installEventFilter(this);
    connect(m_textEditor, &QLineEdit::returnPressed, this, &OverlayWidget::onCommitText);

    // OCR Service & Toast Timer
    m_ocrService = std::make_unique<core::OcrService>(this);
    m_toastTimer = new QTimer(this);
    m_toastTimer->setSingleShot(true);
    connect(m_toastTimer, &QTimer::timeout, this, [this]() {
        m_toastMessage.clear();
        update();
    });

    // Floating Text Selection Bubble
    m_textBubble = new TextSelectionBubble(this);
    connect(m_textBubble, &TextSelectionBubble::copyRequested, this, [this]() {
        showToast("已复制选中文本到剪贴板");
    });

    connect(m_selectionModel.get(), &SelectionModel::rectChanged, this, &OverlayWidget::onSelectionChanged);
    connect(m_selectionModel.get(), &SelectionModel::stateChanged, this, &OverlayWidget::onSelectionStateChanged);
    connect(m_annotationEngine.get(), &annotation::AnnotationEngine::stateChanged, this, [this]() {
        if (m_toolbar) {
            m_toolbar->setCanUndo(m_annotationEngine->canUndo());
            m_toolbar->setCanRedo(m_annotationEngine->canRedo());
        }
        // Undo / redo / delete may drop the selected item from the engine.
        if (m_selectedAnnotation) {
            const auto& items = m_annotationEngine->items();
            if (std::find(items.begin(), items.end(), m_selectedAnnotation) == items.end()) {
                clearAnnotationSelection();
            }
        }
        update();
    });

    connect(m_toolbar, &Toolbar::toolSelected, this, &OverlayWidget::onToolSelected);
    connect(m_toolbar, &Toolbar::colorChanged, this, &OverlayWidget::onColorChanged);
    connect(m_toolbar, &Toolbar::strokeWidthChanged, this, &OverlayWidget::onStrokeWidthChanged);
    connect(m_toolbar, &Toolbar::textFontChanged, this, &OverlayWidget::onTextFontChanged);
    connect(m_toolbar, &Toolbar::filterParamsChanged, this, &OverlayWidget::onFilterParamsChanged);
    connect(m_toolbar, &Toolbar::stepParamsChanged, this, &OverlayWidget::onStepParamsChanged);
    connect(m_toolbar, &Toolbar::undoTriggered, this, &OverlayWidget::onUndo);
    connect(m_toolbar, &Toolbar::redoTriggered, this, &OverlayWidget::onRedo);
    connect(m_toolbar, &Toolbar::pinTriggered, this, &OverlayWidget::onPin);
    connect(m_toolbar, &Toolbar::longCaptureTriggered, this, &OverlayWidget::onLongCapture);
    connect(m_toolbar, &Toolbar::ocrTriggered, this, &OverlayWidget::onOcr);
    connect(m_toolbar, &Toolbar::saveTriggered, this, &OverlayWidget::onSave);
    connect(m_toolbar, &Toolbar::copyTriggered, this, &OverlayWidget::onCopy);
    connect(m_toolbar, &Toolbar::closeTriggered, this, &OverlayWidget::onClose);
    connect(m_toolbar, &Toolbar::sizeChanged, this, &OverlayWidget::updateToolbarPosition);
}

void OverlayWidget::startSmartDetect() {
    if (!m_fullDesktopImage || m_fullDesktopImage->isNull())
        return;
    QRect srcRect(
        std::round((m_target.logicalGeometry.x() - m_desktopGeometry.x()) * m_target.dpr),
        std::round((m_target.logicalGeometry.y() - m_desktopGeometry.y()) * m_target.dpr),
        std::round(m_target.logicalGeometry.width() * m_target.dpr),
        std::round(m_target.logicalGeometry.height() * m_target.dpr)
    );
    QImage crop = m_fullDesktopImage->copy(srcRect);
    // 把全局逻辑坐标的窗口 seed 换算成本屏物理坐标
    std::vector<QRect> seedsPhys;
    seedsPhys.reserve(m_smartSeeds.size());
    const qreal dpr = m_target.dpr;
    for (const QRect& s : m_smartSeeds) {
        const QRect local = s.translated(-m_target.logicalGeometry.topLeft());
        QRect phys(std::round(local.x() * dpr), std::round(local.y() * dpr),
                   std::round(local.width() * dpr), std::round(local.height() * dpr));
        phys = phys.intersected(QRect(0, 0, crop.width(), crop.height()));
        if (phys.width() > 8 && phys.height() > 8)
            seedsPhys.push_back(phys);
    }
    if (ocrOverlayDbg())
        qWarning() << "[SmartSeed] global" << m_smartSeeds.size()
                   << "-> phys" << seedsPhys.size() << "for" << m_target.logicalGeometry;
    m_smartPending = std::make_unique<std::future<std::vector<core::SmartCandidate>>>(
        std::async(std::launch::async, [img = std::move(crop), seeds = std::move(seedsPhys)]() {
            return core::smartDetect(img, std::move(seeds));
        }));
}

bool OverlayWidget::pollSmartCandidates() {
    if (!m_smartReady && m_smartPending
        && m_smartPending->wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
        m_smartCandidates = m_smartPending->get();
        m_smartPending.reset();
        m_smartReady = true;
        if (ocrOverlayDbg()) {
            for (const auto& c : m_smartCandidates)
                qWarning() << "[SmartCand]" << (c.seed ? "SEED" : "cv") << "q" << c.quality << c.rect;
        }
    }
    return m_smartReady;
}

QPointF OverlayWidget::toScreenPhysical(const QPoint& globalPos) const {
    return QPointF((globalPos.x() - m_target.logicalGeometry.x()) * m_target.dpr,
                   (globalPos.y() - m_target.logicalGeometry.y()) * m_target.dpr);
}

QRect OverlayWidget::toGlobalLogical(const QRect& physical) const {
    return QRect(qRound(physical.x() / m_target.dpr) + m_target.logicalGeometry.x(),
                 qRound(physical.y() / m_target.dpr) + m_target.logicalGeometry.y(),
                 qRound(physical.width() / m_target.dpr),
                 qRound(physical.height() / m_target.dpr));
}

QRect OverlayWidget::screenBoundsPhysical() const {
    return QRect(0, 0,
                 int(std::round(m_target.logicalGeometry.width() * m_target.dpr)),
                 int(std::round(m_target.logicalGeometry.height() * m_target.dpr)));
}

void OverlayWidget::showOverlay() {
    if (ocrOverlayDbg())
        qWarning() << "[OvShow] target" << m_target.logicalGeometry << "dpr" << m_target.dpr
                   << "desktop" << m_desktopGeometry << "pixmapSz" << m_fullDesktopPixmap.size();
    showFullScreen();
    raise();
    activateWindow();
}

void OverlayWidget::enterLongCaptureMode() {
    if (m_longCaptureMode) return;
    m_longCaptureMode = true;
    m_magnifier->hide();
    m_toolbar->hide();
    if (m_textBubble) m_textBubble->hideBubble();
    update();
}

void OverlayWidget::setLongCaptureInputRegion(
    const QRect& globalSelection,
    const QRect& localPanelRect
) {
    if (!m_longCaptureMode) return;

    const QRect localSelection = globalSelection.translated(-m_target.logicalGeometry.topLeft());
    QRegion inputRegion(localPanelRect);
    if (!localSelection.isEmpty()) {
        const QRect outer = localSelection.adjusted(-4, -4, 4, 4).intersected(rect());
        const QRect inner = localSelection.adjusted(4, 4, -4, -4).intersected(rect());
        inputRegion += QRegion(outer).subtracted(QRegion(inner));
    }
    if (inputRegion.isEmpty()) {
        // A null Wayland input region means "accept everywhere"; leave one
        // harmless pixel so other screens stay pass-through.
        inputRegion = QRegion(QRect(0, 0, 1, 1));
    }
    setMask(inputRegion);
}

void OverlayWidget::showToast(const QString& msg) {
    m_toastMessage = msg;
    m_toastTimer->start(1800);
    update();
}

void OverlayWidget::triggerOcrScan() {
    if (!m_selectionModel->hasSelection()) return;
    QRect globalSel = m_selectionModel->rect();
    if (globalSel.width() < 10 || globalSel.height() < 10) return;

    QRect physRect(
        std::round((globalSel.x() - m_desktopGeometry.x()) * m_target.dpr),
        std::round((globalSel.y() - m_desktopGeometry.y()) * m_target.dpr),
        std::round(globalSel.width() * m_target.dpr),
        std::round(globalSel.height() * m_target.dpr)
    );
    QPixmap crop = m_fullDesktopPixmap.copy(physRect);
    if (crop.isNull()) return;
    if (ocrOverlayDbg())
        qWarning() << "[OvScan] dpr" << m_target.dpr << "pixDpr" << m_fullDesktopPixmap.devicePixelRatio()
                   << "globalSel" << globalSel << "physRect" << physRect << "crop" << crop.size()
                   << "desktopGeom" << m_desktopGeometry << "targetGeom" << m_target.logicalGeometry;
    crop.save("/tmp/ov_crop.png");

    m_ocrModel.clearResult();
    if (m_textBubble) {
        m_textBubble->hideBubble();
    }

    m_ocrService->recognizeAsync(crop, m_target.dpr, [this](const core::OcrResult& res) {
        if (res.success) {
            m_ocrModel.setResult(res);
            if (ocrOverlayDbg()) {
                qWarning() << "[OvRes]" << m_target.logicalGeometry << "words" << m_ocrModel.wordCount() << "lines" << m_ocrModel.lines().size();
                const auto& lines = m_ocrModel.lines();
                for (size_t li = 0; li < lines.size() && li < 4; ++li) {
                    const auto& L = lines[li];
                    qWarning() << "[OvRes] line" << li << L.logicalRect << "wordIdx" << L.wordIndices.size()
                               << (L.wordIndices.empty() ? QString() : m_ocrModel.word(L.wordIndices.front()).text);
                }
            }
            update();
        }
    });
}

int OverlayWidget::findOcrWordAt(const QPoint& localPos) const {
    if (!m_ocrModel.hasWords() || !m_selectionModel->hasSelection()) return -1;
    QRect localSel = m_selectionModel->rect().translated(-m_target.logicalGeometry.topLeft());
    if (!localSel.contains(localPos)) return -1;
    return m_ocrModel.findWordAt(localPos - localSel.topLeft());
}

int OverlayWidget::findNearestOcrWordAt(const QPoint& localPos) const {
    if (!m_ocrModel.hasWords() || !m_selectionModel->hasSelection()) return -1;
    QRect localSel = m_selectionModel->rect().translated(-m_target.logicalGeometry.topLeft());
    return m_ocrModel.findNearestWordAt(localPos - localSel.topLeft());
}

void OverlayWidget::updateSelectedOcrRange(int anchorIdx, int currentIdx) {
    m_ocrModel.updateSelectedRange(anchorIdx, currentIdx);
}

QList<QRect> OverlayWidget::getContinuousHighlightRects() const {
    QList<QRect> rects;
    if (!m_ocrModel.hasSelection() || !m_selectionModel->hasSelection()) {
        return rects;
    }

    QRect localSel = m_selectionModel->rect().translated(-m_target.logicalGeometry.topLeft());
    rects = m_ocrModel.highlightRects();
    for (auto& r : rects) {
        r.translate(localSel.topLeft());
    }
    if (ocrOverlayDbg()) {
        qWarning() << "[OvRibbon] n" << rects.size() << "localSel" << localSel
                   << "targetDpr" << m_target.dpr << "selGlobal" << m_selectionModel->rect()
                   << "overlaySize" << size();
        const auto modelRects = m_ocrModel.highlightRects();
        for (int i = 0; i < modelRects.size(); ++i)
            qWarning() << "[OvRibbon] model" << modelRects[i] << "-> local" << rects[i];
    }
    return rects;
}

QString OverlayWidget::getSelectedOcrText() const {
    return m_ocrModel.selectedText();
}

QRect OverlayWidget::getSelectedOcrVisualBoundingRect() const {
    if (!m_selectionModel->hasSelection()) return QRect();
    QRect united = m_ocrModel.selectedBoundingRect();
    if (!united.isNull()) {
        united.translate(m_selectionModel->rect().translated(-m_target.logicalGeometry.topLeft()).topLeft());
    }
    return united;
}

void OverlayWidget::updateTextBubble() {
    if (!m_ocrModel.hasSelection() || !m_selectionModel->hasSelection()) {
        if (m_textBubble) {
            m_textBubble->hideBubble();
        }
        return;
    }

    QString text = getSelectedOcrText();
    QRect bounds = getSelectedOcrVisualBoundingRect();
    if (m_textBubble) {
        m_textBubble->updateBubble(text, bounds);
    }
}

void OverlayWidget::paintEvent(QPaintEvent* event) {
    Q_UNUSED(event);
    QPainter painter(this);
    painter.setRenderHint(QPainter::Antialiasing);
    painter.setRenderHint(QPainter::SmoothPixmapTransform);

    if (m_longCaptureMode) {
        // Drop the frozen initial screenshot from the translucent backing store.
        painter.setCompositionMode(QPainter::CompositionMode_Source);
        painter.fillRect(rect(), Qt::transparent);
        painter.setCompositionMode(QPainter::CompositionMode_SourceOver);
        if (m_selectionModel->hasSelection()) {
            // Draw the outline outside the captured rectangle so the live page stays clean.
            QRect localSel = m_selectionModel->rect().translated(-m_target.logicalGeometry.topLeft());
            painter.setPen(QPen(QColor("#1677ff"), 2, Qt::DashLine));
            painter.setBrush(Qt::NoBrush);
            painter.drawRect(localSel.adjusted(-3, -3, 3, 3));
        }
        return;
    }

    // 1. Draw desktop background slice (1:1 hardware blit if pre-sliced)
    if (!m_screenPixmap.isNull()) {
        painter.drawPixmap(0, 0, m_screenPixmap);
    } else if (!m_fullDesktopPixmap.isNull()) {
        QRect srcRect(
            std::round((m_target.logicalGeometry.x() - m_desktopGeometry.x()) * m_target.dpr),
            std::round((m_target.logicalGeometry.y() - m_desktopGeometry.y()) * m_target.dpr),
            std::round(m_target.logicalGeometry.width() * m_target.dpr),
            std::round(m_target.logicalGeometry.height() * m_target.dpr)
        );
        painter.drawPixmap(rect(), m_fullDesktopPixmap, srcRect);
    }

    QRect globalSel = m_selectionModel->rect();
    QRect localSel = globalSel.translated(-m_target.logicalGeometry.topLeft());

    // 2. Dim mask outside selection
    QRegion dimRegion(rect());
    if (m_selectionModel->hasSelection()) {
        dimRegion = dimRegion.subtracted(QRegion(localSel));
    }
    painter.setClipRegion(dimRegion);
    painter.fillRect(rect(), QColor(0, 0, 0, 110));
    painter.setClipping(false);

    // 2.5 智能选区候选高亮（无选区时）
    if (!m_selectionModel->hasSelection() && m_smartHoverRect.isValid()) {
        const QRect smartLocal = toGlobalLogical(m_smartHoverRect)
                                     .translated(-m_target.logicalGeometry.topLeft());
        painter.setPen(QPen(QColor("#1677ff"), 2));
        painter.setBrush(QColor(22, 119, 255, 28));
        painter.drawRect(smartLocal);
    }

    // 3. Render OCR highlights and annotations clipped to selection box
    if (m_selectionModel->hasSelection()) {
        painter.save();
        painter.setClipRect(localSel);

        // A. Continuous Selected OCR text highlight ribbons
        auto highlightRects = getContinuousHighlightRects();
        for (const auto& hr : highlightRects) {
            painter.setPen(QPen(QColor(22, 119, 255, 220), 1.2));
            painter.setBrush(QColor(22, 119, 255, 110));
            painter.drawRoundedRect(hr, 3, 3);
        }

        // B. Hovered OCR text box (if not already selected)
        if (m_ocrModel.hoveredIndex() >= 0 && m_ocrModel.hoveredIndex() < m_ocrModel.wordCount()) {
            if (!m_ocrModel.isSelected(m_ocrModel.hoveredIndex())) {
                const auto& item = m_ocrModel.word(m_ocrModel.hoveredIndex());
                QRect wordRect = item.logicalRect.translated(localSel.topLeft());
                painter.setPen(QPen(QColor(22, 119, 255, 180), 1, Qt::DashLine));
                painter.setBrush(QColor(22, 119, 255, 35));
                painter.drawRoundedRect(wordRect.adjusted(-1, -1, 1, 1), 3, 3);
            }
        }

        // C. Vector annotations
        painter.translate(-m_target.logicalGeometry.topLeft());
        m_annotationEngine->draw(painter);

        if (m_previewItem) {
            m_previewItem->draw(painter);
        }

        if (m_selectedAnnotation) {
            drawAnnotationSelection(painter);
        }
        painter.restore();
    }

    // 4. Render selection box outline & handles
    if (m_selectionModel->hasSelection()) {
        painter.setPen(QPen(QColor("#1677ff"), 2));
        painter.setBrush(Qt::NoBrush);
        painter.drawRect(localSel);

        // 8 Handles
        const HandlePosition positions[] = {
            HandlePosition::TopLeft, HandlePosition::Top, HandlePosition::TopRight,
            HandlePosition::Right, HandlePosition::BottomRight, HandlePosition::Bottom,
            HandlePosition::BottomLeft, HandlePosition::Left
        };
        for (auto pos : positions) {
            QRect hr = m_selectionModel->handleRect(pos, 8).translated(-m_target.logicalGeometry.topLeft());
            painter.setPen(QPen(QColor("#1677ff"), 2));
            painter.setBrush(Qt::white);
            painter.drawRoundedRect(hr, 2, 2);
        }

        // Geometry badge
        QString dimText = QString("%1 × %2").arg(globalSel.width()).arg(globalSel.height());
        QFont font = painter.font();
        font.setPixelSize(11);
        font.setBold(true);
        painter.setFont(font);

        int badgeW = 86;
        int badgeH = 22;
        int badgeX = localSel.left();
        int badgeY = localSel.top() - badgeH - 5;
        if (badgeY < 5) badgeY = localSel.top() + 5;

        QRect badgeRect(badgeX, badgeY, badgeW, badgeH);
        painter.setPen(QPen(QColor(255, 255, 255, 40), 1));
        painter.setBrush(QColor(20, 20, 24, 230));
        painter.drawRoundedRect(badgeRect, 4, 4);

        painter.setPen(Qt::white);
        painter.drawText(badgeRect, Qt::AlignCenter, dimText);
    }

    // 5. Toast feedback notification
    if (!m_toastMessage.isEmpty()) {
        painter.save();
        QFont f = painter.font();
        f.setPixelSize(13);
        f.setBold(true);
        painter.setFont(f);
        QFontMetrics fm(f);
        int tw = fm.horizontalAdvance(m_toastMessage) + 36;
        int th = 34;
        QRect toastRect((width() - tw) / 2, 24, tw, th);
        painter.setPen(QPen(QColor(22, 119, 255, 200), 1.5));
        painter.setBrush(QColor(20, 20, 26, 240));
        painter.drawRoundedRect(toastRect, 8, 8);
        painter.setPen(Qt::white);
        painter.drawText(toastRect, Qt::AlignCenter, m_toastMessage);
        painter.restore();
    }
}

bool OverlayWidget::isNearSelectionBorder(const QPoint& globalPos, int margin) const {
    if (!m_selectionModel->hasSelection()) return false;
    QRect r = m_selectionModel->rect();
    QRect outer = r.adjusted(-margin, -margin, margin, margin);
    QRect inner = r.adjusted(margin, margin, -margin, -margin);
    return outer.contains(globalPos) && !inner.contains(globalPos);
}

void OverlayWidget::mousePressEvent(QMouseEvent* event) {
    if (ocrOverlayDbg())
        qWarning() << "[OvPress] local" << event->pos() << "global" << event->globalPosition().toPoint()
                   << "btn" << event->button();
    if (m_longCaptureMode) {
        event->ignore();
        return;
    }
    if (m_textEditor && m_textEditor->isVisible()) {
        // The click that dismisses the editor only commits. Consume it so it
        // cannot also start a new selection / drag an annotation underneath.
        onCommitText();
        event->accept();
        return;
    }

    if (event->button() == Qt::LeftButton) {
        QPoint globalPos = event->globalPosition().toPoint();
        auto tool = m_annotationEngine->currentTool();

        // 1. Resizing via 8 handles ALWAYS takes top priority (even when a drawing tool or subtoolbar is active)
        if (m_selectionModel->hasSelection()) {
            auto handle = m_selectionModel->hitTestHandles(globalPos, 14);
            if (handle != HandlePosition::None) {
                m_selectionModel->setActiveHandle(handle);
                m_selectionModel->setState(SelectionState::Resizing);
                m_dragStartPos = globalPos;
                m_preDragRect = m_selectionModel->rect();
                return;
            }

            // 2. Moving via selection border margin (6px) ALWAYS moves selection box
            if (isNearSelectionBorder(globalPos, 6)) {
                m_selectionModel->setState(SelectionState::Moving);
                m_dragStartPos = globalPos;
                m_preDragRect = m_selectionModel->rect();
                return;
            }
        }

        // 3. Pointer mode (tool == None)
        if (tool == annotation::ToolType::None) {
            // Annotations are drawn on top of the screenshot, so they get the
            // first shot at the click: select for moving, or grab a resize handle.
            if (m_selectedAnnotation) {
                HandlePosition annotationHandle = annotationHandleAt(globalPos);
                if (annotationHandle != HandlePosition::None) {
                    beginAnnotationResize(annotationHandle);
                    return;
                }
            }
            if (m_selectionModel->hasSelection()
                && m_selectionModel->rect().contains(globalPos)) {
                if (auto hitItem = annotationItemAt(globalPos)) {
                    selectAnnotation(hitItem);
                    m_annotationDragging = true;
                    m_annotationDragLastPos = globalPos;
                    update();
                    return;
                }
            }
            if (m_selectedAnnotation) {
                clearAnnotationSelection();
            }

            // Check if user clicked an OCR text word
            int hitWord = findOcrWordAt(event->pos());
            if (ocrOverlayDbg())
                qWarning() << "[OvHit] pos" << event->pos() << "hit" << hitWord << "nWords" << m_ocrModel.wordCount();
            if (hitWord != -1) {
                m_isSelectingText = true;
                m_textSelectStart = event->pos();
                m_textSelectCurrent = event->pos();
                m_textSelectAnchorIndex = hitWord;
                m_ocrModel.selectSingle(hitWord);
                if (m_textBubble) {
                    m_textBubble->hideBubble();
                }
                update();
                return;
            }

            // Click outside any word: if text was selected, clear it
            if (m_ocrModel.hasSelection()) {
                m_ocrModel.clearSelection();
                m_textSelectAnchorIndex = -1;
                if (m_textBubble) {
                    m_textBubble->hideBubble();
                }
                update();
            }

            // Inside selection box -> Move
            if (m_selectionModel->hasSelection() && m_selectionModel->rect().contains(globalPos)) {
                m_selectionModel->setState(SelectionState::Moving);
                m_dragStartPos = globalPos;
                m_preDragRect = m_selectionModel->rect();
                return;
            }

            // Start new selection
            m_smartPressPos = globalPos;
            m_selectionModel->clear();
            m_selectionModel->setState(SelectionState::Selecting);
            m_dragStartPos = globalPos;
            m_selectionModel->setRect(QRect(globalPos, QSize(1, 1)));
            m_toolbar->hide();
        } else {
            // 4. Drawing tool active
            if (!m_selectionModel->hasSelection() || !m_selectionModel->rect().contains(globalPos)) {
                return; // Only draw within selection box
            }

            m_dragStartPos = globalPos;
            QColor col = m_annotationEngine->currentColor();
            int sw = m_annotationEngine->currentStrokeWidth();

            switch (tool) {
            case annotation::ToolType::Rectangle:
                m_previewItem = std::make_shared<annotation::RectItem>(QRect(globalPos, QSize(0, 0)), col, sw);
                break;
            case annotation::ToolType::Ellipse:
                m_previewItem = std::make_shared<annotation::EllipseItem>(QRect(globalPos, QSize(0, 0)), col, sw);
                break;
            case annotation::ToolType::Line:
                m_previewItem = std::make_shared<annotation::LineItem>(globalPos, globalPos, col, sw);
                break;
            case annotation::ToolType::Arrow:
                m_previewItem = std::make_shared<annotation::ArrowItem>(globalPos, globalPos, col, sw);
                break;
            case annotation::ToolType::Pen:
                m_previewItem = std::make_shared<annotation::PathItem>(QList<QPoint>{globalPos}, col, sw, false);
                break;
            case annotation::ToolType::Highlighter:
                m_previewItem = std::make_shared<annotation::PathItem>(QList<QPoint>{globalPos}, col, sw, true);
                break;
            case annotation::ToolType::StepNumber: {
                int num = m_annotationEngine->nextStepNumber();
                int sz = m_annotationEngine->currentStepSize();
                auto item = std::make_shared<annotation::StepNumberItem>(globalPos, num, col, sz);
                m_annotationEngine->addItem(item);
                m_previewItem = nullptr;
                update();
                break;
            }
            case annotation::ToolType::Text: {
                showTextEditorAt(globalPos, QString(),
                                 m_annotationEngine->currentFontFamily(),
                                 m_annotationEngine->currentFontSize(), col);
                m_editingTextItem.reset();
                break;
            }
            case annotation::ToolType::Mosaic: {
                auto filterItem = std::make_shared<annotation::FilterItem>(
                    QRect(globalPos, QSize(0, 0)), false, m_annotationEngine->currentFilterIntensity()
                );
                m_previewItem = filterItem;
                break;
            }
            case annotation::ToolType::Blur: {
                auto filterItem = std::make_shared<annotation::FilterItem>(
                    QRect(globalPos, QSize(0, 0)), true, m_annotationEngine->currentFilterIntensity()
                );
                m_previewItem = filterItem;
                break;
            }
            default:
                break;
            }
        }
        update();
    } else if (event->button() == Qt::RightButton) {
        if (m_annotationEngine->currentTool() != annotation::ToolType::None) {
            m_annotationEngine->setTool(annotation::ToolType::None);
            m_toolbar->setSelectedTool(annotation::ToolType::None);
            m_previewItem = nullptr;
            clearAnnotationSelection();
            update();
        } else if (m_selectedAnnotation) {
            clearAnnotationSelection();
        } else if (m_ocrModel.hasSelection()) {
            m_ocrModel.clearSelection();
            m_textSelectAnchorIndex = -1;
            updateTextBubble();
            update();
        } else if (m_selectionModel->hasSelection()) {
            m_selectionModel->clear();
            m_toolbar->hide();
            if (m_textBubble) m_textBubble->hideBubble();
            m_ocrModel.clearResult();
            update();
        } else {
            onClose();
        }
    }
}

void OverlayWidget::mouseMoveEvent(QMouseEvent* event) {
    if (m_longCaptureMode) {
        event->ignore();
        return;
    }
    QPoint globalPos = event->globalPosition().toPoint();
    QPoint localPos = event->pos();
    auto state = m_selectionModel->state();

    // 1. Update magnifier during new selection or idle
    if (state == SelectionState::Idle || state == SelectionState::Selecting) {
        if (m_fullDesktopImage && !m_fullDesktopImage->isNull()) {
            m_magnifier->updateSample(globalPos, *m_fullDesktopImage, m_target.dpr);
        }
        positionMagnifier(localPos);
        m_magnifier->show();
    } else {
        m_magnifier->hide();
    }

    // 1.5 智能选区：空闲且无选区时，悬停吸附候选
    if (state == SelectionState::Idle && !m_selectionModel->hasSelection()
        && m_annotationEngine->currentTool() == annotation::ToolType::None) {
        if (pollSmartCandidates()) {
            const QRect next = m_smartCursor.hover(m_smartCandidates, toScreenPhysical(globalPos),
                                                   m_smartHoverRect, screenBoundsPhysical());
            if (next != m_smartHoverRect) {
                m_smartHoverRect = next;
                update();
            }
        }
    }

    // 2. Active selection box operations (ALWAYS executed, regardless of active tool)
    if (state == SelectionState::Selecting) {
        m_selectionModel->setRect(QRect(m_dragStartPos, globalPos).normalized());
        return;
    } else if (state == SelectionState::Moving) {
        QPoint delta = globalPos - m_dragStartPos;
        m_selectionModel->setRect(m_preDragRect.translated(delta));
        return;
    } else if (state == SelectionState::Resizing) {
        QRect r = m_preDragRect;
        QPoint delta = globalPos - m_dragStartPos;
        auto handle = m_selectionModel->activeHandle();

        if (handle == HandlePosition::TopLeft) r.setTopLeft(r.topLeft() + delta);
        else if (handle == HandlePosition::Top) r.setTop(r.top() + delta.y());
        else if (handle == HandlePosition::TopRight) r.setTopRight(r.topRight() + delta);
        else if (handle == HandlePosition::Right) r.setRight(r.right() + delta.x());
        else if (handle == HandlePosition::BottomRight) r.setBottomRight(r.bottomRight() + delta);
        else if (handle == HandlePosition::Bottom) r.setBottom(r.bottom() + delta.y());
        else if (handle == HandlePosition::BottomLeft) r.setBottomLeft(r.bottomLeft() + delta);
        else if (handle == HandlePosition::Left) r.setLeft(r.left() + delta.x());

        m_selectionModel->setRect(r.normalized());
        return;
    }

    // 2.5 Annotation item move / resize in progress
    if (m_annotationResizing) {
        updateAnnotationResize(globalPos);
        return;
    }
    if (m_annotationDragging) {
        moveSelectedAnnotation(globalPos);
        return;
    }

    // 3. Text dragging selection in progress
    if (m_isSelectingText) {
        m_textSelectCurrent = localPos;
        int nearestWord = findNearestOcrWordAt(localPos);
        if (nearestWord != -1 && m_textSelectAnchorIndex != -1) {
            updateSelectedOcrRange(m_textSelectAnchorIndex, nearestWord);
            if (ocrOverlayDbg())
                qWarning() << "[OvDrag] anchor" << m_textSelectAnchorIndex << "cur" << nearestWord
                           << "nSel" << m_ocrModel.selectedIndices().size()
                           << "wordRect" << m_ocrModel.word(nearestWord).logicalRect;
        }
        update();
        return;
    }

    // 4. Drawing in progress (mouse button pressed while drawing tool active)
    auto tool = m_annotationEngine->currentTool();
    if (tool != annotation::ToolType::None && (event->buttons() & Qt::LeftButton)) {
        if (m_previewItem) {
            if (auto rectItem = std::dynamic_pointer_cast<annotation::RectItem>(m_previewItem)) {
                rectItem->rect = QRect(m_dragStartPos, globalPos).normalized();
            } else if (auto ellipseItem = std::dynamic_pointer_cast<annotation::EllipseItem>(m_previewItem)) {
                ellipseItem->rect = QRect(m_dragStartPos, globalPos).normalized();
            } else if (auto lineItem = std::dynamic_pointer_cast<annotation::LineItem>(m_previewItem)) {
                lineItem->end = globalPos;
            } else if (auto arrowItem = std::dynamic_pointer_cast<annotation::ArrowItem>(m_previewItem)) {
                arrowItem->end = globalPos;
            } else if (auto pathItem = std::dynamic_pointer_cast<annotation::PathItem>(m_previewItem)) {
                pathItem->addPoint(globalPos);
            } else if (auto filterItem = std::dynamic_pointer_cast<annotation::FilterItem>(m_previewItem)) {
                filterItem->rect = QRect(m_dragStartPos, globalPos).normalized();
                if (m_fullDesktopImage) {
                    filterItem->applyFilter(*m_fullDesktopImage, m_target.dpr);
                }
            }
            update();
        }
        return;
    }

    // 5. Dynamic Hover cursor updates (when mouse is not pressed)
    if (m_selectionModel->hasSelection()) {
        // Handles check (takes highest priority for cursor)
        auto handle = m_selectionModel->hitTestHandles(globalPos, 14);
        if (handle != HandlePosition::None) {
            switch (handle) {
            case HandlePosition::TopLeft:
            case HandlePosition::BottomRight:
                setCursor(Qt::SizeFDiagCursor);
                break;
            case HandlePosition::TopRight:
            case HandlePosition::BottomLeft:
                setCursor(Qt::SizeBDiagCursor);
                break;
            case HandlePosition::Top:
            case HandlePosition::Bottom:
                setCursor(Qt::SizeVerCursor);
                break;
            case HandlePosition::Left:
            case HandlePosition::Right:
                setCursor(Qt::SizeHorCursor);
                break;
            default:
                break;
            }
            return;
        }

        // 6px border check -> SizeAllCursor (move selection box)
        if (isNearSelectionBorder(globalPos, 6)) {
            setCursor(Qt::SizeAllCursor);
            return;
        }

        // Inside selection box
        if (m_selectionModel->rect().contains(globalPos)) {
            if (tool == annotation::ToolType::None) {
                // Selected annotation: resize handles take priority, then the item itself.
                if (m_selectedAnnotation) {
                    HandlePosition annotationHandle = annotationHandleAt(globalPos);
                    if (annotationHandle != HandlePosition::None) {
                        switch (annotationHandle) {
                        case HandlePosition::TopLeft:
                        case HandlePosition::BottomRight:
                            setCursor(Qt::SizeFDiagCursor);
                            break;
                        case HandlePosition::TopRight:
                        case HandlePosition::BottomLeft:
                            setCursor(Qt::SizeBDiagCursor);
                            break;
                        case HandlePosition::Top:
                        case HandlePosition::Bottom:
                            setCursor(Qt::SizeVerCursor);
                            break;
                        case HandlePosition::Left:
                        case HandlePosition::Right:
                            setCursor(Qt::SizeHorCursor);
                            break;
                        default:
                            break;
                        }
                        return;
                    }
                }
                if (annotationItemAt(globalPos)) {
                    if (m_ocrModel.hoveredIndex() != -1) {
                        m_ocrModel.setHoveredIndex(-1);
                        update();
                    }
                    setCursor(Qt::SizeAllCursor);
                    return;
                }

                int hitWord = findOcrWordAt(localPos);
                if (ocrOverlayDbg()) {
                    static QPoint lastLoggedHoverPos{-9999, -9999};
                    if (localPos != lastLoggedHoverPos) {
                        lastLoggedHoverPos = localPos;
                        qWarning() << "[OvHover] pos" << localPos << "hit" << hitWord << "nWords" << m_ocrModel.wordCount();
                    }
                }
                if (hitWord != -1) {
                    if (m_ocrModel.hoveredIndex() != hitWord) {
                        m_ocrModel.setHoveredIndex(hitWord);
                        update();
                    }
                    setCursor(Qt::IBeamCursor);
                    return;
                } else {
                    if (m_ocrModel.hoveredIndex() != -1) {
                        m_ocrModel.setHoveredIndex(-1);
                        update();
                    }
                    setCursor(Qt::SizeAllCursor);
                    return;
                }
            } else {
                setCursor(Qt::CrossCursor);
                return;
            }
        }
    }

    // Outside selection box
    setCursor(Qt::CrossCursor);
}

void OverlayWidget::wheelEvent(QWheelEvent* event) {
    if (m_longCaptureMode) {
        event->ignore();
        return;
    }
    if (m_selectionModel->state() != SelectionState::Idle || m_selectionModel->hasSelection()) {
        QWidget::wheelEvent(event);
        return;
    }

    int delta = event->angleDelta().y();
    if (delta == 0) {
        delta = event->pixelDelta().y() * 8;
    }

    // 智能选区：已有候选时，滚轮切换层级（向上=扩大到父区域，向下=进入子区域）
    if (m_smartHoverRect.isValid()) {
        pollSmartCandidates();
        if (m_smartReady) {
            const int dir = delta > 0 ? 1 : (delta < 0 ? -1 : 0);
            if (dir != 0) {
                const QRect next = m_smartCursor.step(m_smartCandidates, toScreenPhysical(event->globalPosition().toPoint()),
                                                      m_smartHoverRect, screenBoundsPhysical(), dir);
                if (next != m_smartHoverRect) {
                    m_smartHoverRect = next;
                    update();
                }
                event->accept();
                return;
            }
        }
    }

    m_magnifierWheelRemainder += static_cast<qreal>(delta) / 120.0;
    int steps = static_cast<int>(m_magnifierWheelRemainder);
    if (steps != 0) {
        m_magnifierWheelRemainder -= steps;
        m_magnifier->adjustZoom(steps);
    }

    QPoint localPos = event->position().toPoint();
    if (m_fullDesktopImage && !m_fullDesktopImage->isNull()) {
        m_magnifier->updateSample(event->globalPosition().toPoint(), *m_fullDesktopImage, m_target.dpr);
    }
    positionMagnifier(localPos);
    m_magnifier->show();
    event->accept();
}

void OverlayWidget::positionMagnifier(const QPoint& localPos) {
    int magX = localPos.x() + 20;
    int magY = localPos.y() + 20;
    if (magX + m_magnifier->width() > width()) {
        magX = localPos.x() - m_magnifier->width() - 20;
    }
    if (magY + m_magnifier->height() > height()) {
        magY = localPos.y() - m_magnifier->height() - 20;
    }
    magX = std::clamp(magX, 0, std::max(0, width() - m_magnifier->width()));
    magY = std::clamp(magY, 0, std::max(0, height() - m_magnifier->height()));
    m_magnifier->move(magX, magY);
}

void OverlayWidget::mouseReleaseEvent(QMouseEvent* event) {
    if (ocrOverlayDbg())
        qWarning() << "[OvRelease] local" << event->pos() << "global" << event->globalPosition().toPoint()
                   << "state" << static_cast<int>(m_selectionModel->state())
                   << "hasSel" << m_selectionModel->hasSelection();
    if (m_longCaptureMode) {
        event->ignore();
        return;
    }
    if (event->button() == Qt::LeftButton) {
        if (m_isSelectingText) {
            m_isSelectingText = false;
            updateTextBubble();
            update();
            return;
        }

        if (m_annotationDragging || m_annotationResizing) {
            m_annotationDragging = false;
            m_annotationResizing = false;
            m_annotationResizeHandle = HandlePosition::None;
            update();
            return;
        }

        auto state = m_selectionModel->state();
        if (state == SelectionState::Selecting) {
            // 单击（未拖动）且悬停候选有效 → 确认智能选区
            const QPoint globalNow = event->globalPosition().toPoint();
            if ((globalNow - m_smartPressPos).manhattanLength() <= 4
                && m_smartReady && m_smartHoverRect.isValid()) {
                m_selectionModel->setRect(toGlobalLogical(m_smartHoverRect));
                m_smartHoverRect = QRect();
            }
            if (m_selectionModel->hasSelection()) {
                m_selectionModel->setState(SelectionState::Selected);
            } else {
                m_selectionModel->clear();
            }
        } else if (state == SelectionState::Moving || state == SelectionState::Resizing) {
            m_selectionModel->setState(SelectionState::Selected);
            updateToolbarPosition();
            triggerOcrScan();
        }

        if (m_previewItem) {
            m_annotationEngine->addItem(m_previewItem);
            m_previewItem = nullptr;
        }

        updateToolbarPosition();
        update();
    }
}

void OverlayWidget::mouseDoubleClickEvent(QMouseEvent* event) {
    if (m_longCaptureMode) {
        event->ignore();
        return;
    }
    if (event->button() == Qt::LeftButton && m_annotationEngine->currentTool() == annotation::ToolType::None) {
        const QPoint globalPos = event->globalPosition().toPoint();
        if (m_selectionModel->hasSelection() && m_selectionModel->rect().contains(globalPos)) {
            if (auto textItem = std::dynamic_pointer_cast<annotation::TextItem>(annotationItemAt(globalPos))) {
                m_annotationDragging = false;
                selectAnnotation(textItem);
                openTextEditorForItem(textItem);
                event->accept();
                return;
            }
        }
        int hitWord = findOcrWordAt(event->pos());
        if (hitWord != -1) {
            // Select whole line of text on double click
            m_ocrModel.selectLineOf(hitWord);
            m_textSelectAnchorIndex = m_ocrModel.selectedIndices().empty() ? -1 : m_ocrModel.selectedIndices().front();
            updateTextBubble();
            update();
            event->accept();
            return;
        }
    }
    QWidget::mouseDoubleClickEvent(event);
}

void OverlayWidget::onCommitText() {
    commitTextEditor(true);
}

void OverlayWidget::commitTextEditor(bool autoSelectNew) {
    if (!m_textEditor || !m_textEditor->isVisible()) return;

    const QString text = m_textEditor->text().trimmed();
    m_textEditor->hide();

    if (m_editingTextItem) {
        auto item = m_editingTextItem;
        m_editingTextItem.reset();
        if (text.isEmpty()) {
            m_annotationEngine->removeItem(item);
        } else {
            item->text = text;
            item->pos = m_textEditorPos;
            m_annotationEngine->notifyItemChanged();
        }
    } else if (!text.isEmpty()) {
        auto item = std::make_shared<annotation::TextItem>(
            m_textEditorPos, text,
            m_annotationEngine->currentColor(),
            m_annotationEngine->currentFontSize(),
            m_annotationEngine->currentFontFamily());
        m_annotationEngine->addItem(item);
        showToast(QStringLiteral("文本已添加：拖动可移动，双击可编辑"));

        if (autoSelectNew) {
            // Drop back to pointer mode and select the new text, so it can be
            // moved / restyled immediately after committing.
            m_toolbar->setSelectedTool(annotation::ToolType::None);
            m_annotationEngine->setTool(annotation::ToolType::None);
            selectAnnotation(item);
        }
    }

    setFocus(Qt::OtherFocusReason);
    update();
}

void OverlayWidget::showTextEditorAt(const QPoint& globalPos, const QString& text,
                                     const QString& family, int fontSize, const QColor& color)
{
    if (!m_textEditor) return;
    m_textEditorPos = globalPos;

    const int paintSize = std::clamp(fontSize, 8, 200);
    QFont font = m_textEditor->font();
    if (!family.isEmpty()) font.setFamily(family);
    font.setPixelSize(paintSize);
    font.setBold(true);
    m_textEditor->setFont(font);
    m_textEditor->setStyleSheet(QString(
        "background-color: #24242a; color: %1; border: 2px solid #1677ff; border-radius: 4px; padding: 4px 8px; font-size: %2px; font-weight: bold;"
    ).arg(color.name()).arg(paintSize));

    QFontMetrics fm(font);
    const int maxWidth = std::max(160, width() - 16);
    const int wantedWidth = text.isEmpty() ? 240 : fm.horizontalAdvance(text) + 40;
    const int w = std::clamp(wantedWidth, std::min(220, maxWidth), maxWidth);
    const int h = std::clamp(paintSize + 22, 34, 140);

    QPoint local = globalPos - m_target.logicalGeometry.topLeft();
    const int x = std::clamp(local.x() - 8, 0, std::max(0, width() - w));
    const int y = std::clamp(local.y() - 6, 0, std::max(0, height() - h));
    m_textEditor->setGeometry(x, y, w, h);
    m_textEditor->setText(text);
    m_textEditor->setCursorPosition(m_textEditor->text().size());
    m_textEditor->show();
    m_textEditor->raise();
    m_textEditor->setFocus();
}

void OverlayWidget::openTextEditorForItem(const std::shared_ptr<annotation::TextItem>& item)
{
    if (!item) return;
    m_editingTextItem = item;
    showTextEditorAt(item->pos, item->text, item->fontFamily, item->fontSize, item->color);
    m_textEditor->selectAll();
}

void OverlayWidget::cancelTextEditor()
{
    if (!m_textEditor) return;
    m_textEditor->hide();
    m_textEditor->clear();
    m_editingTextItem.reset();
    setFocus(Qt::OtherFocusReason);
    update();
}

bool OverlayWidget::eventFilter(QObject* watched, QEvent* event)
{
    // A QLineEdit ignores Return so the default button can handle it; the event
    // would then bubble up to OverlayWidget::keyPressEvent and close the
    // overlay via the copy shortcut. Consume it here and commit instead.
    if (watched == m_textEditor && event->type() == QEvent::KeyPress) {
        auto* keyEvent = static_cast<QKeyEvent*>(event);
        if (keyEvent->key() == Qt::Key_Return || keyEvent->key() == Qt::Key_Enter) {
            onCommitText();
            return true;
        }
        if (keyEvent->key() == Qt::Key_Escape) {
            cancelTextEditor();
            return true;
        }
    }
    return QWidget::eventFilter(watched, event);
}

std::shared_ptr<annotation::AnnotationItem> OverlayWidget::annotationItemAt(const QPoint& globalPos) const
{
    const auto& items = m_annotationEngine->items();
    for (auto it = items.rbegin(); it != items.rend(); ++it) {
        if (*it && (*it)->contains(globalPos)) {
            return *it;
        }
    }
    return nullptr;
}

void OverlayWidget::selectAnnotation(const std::shared_ptr<annotation::AnnotationItem>& item)
{
    if (!item) return;
    if (m_selectedAnnotation != item) {
        if (m_selectedAnnotation) m_selectedAnnotation->isSelected = false;
        m_selectedAnnotation = item;
        item->isSelected = true;
    }
    m_ocrModel.setHoveredIndex(-1);
    syncToolbarToSelection();
    update();
}

void OverlayWidget::clearAnnotationSelection()
{
    if (m_textEditor && m_textEditor->isVisible()) {
        cancelTextEditor();
    }
    if (m_selectedAnnotation) {
        m_selectedAnnotation->isSelected = false;
        m_selectedAnnotation.reset();
    }
    m_annotationDragging = false;
    m_annotationResizing = false;
    m_annotationResizeHandle = HandlePosition::None;
    if (m_toolbar) m_toolbar->hideItemProperties();
    update();
}

void OverlayWidget::deleteSelectedAnnotation()
{
    if (!m_selectedAnnotation) return;
    if (m_editingTextItem == m_selectedAnnotation) cancelTextEditor();
    auto item = m_selectedAnnotation;
    m_annotationEngine->removeItem(item);
    clearAnnotationSelection();
    update();
}

QRect OverlayWidget::annotationFrameRect() const
{
    auto item = m_selectedAnnotation;
    if (!item) return QRect();
    if (auto rectItem = std::dynamic_pointer_cast<annotation::RectItem>(item)) return rectItem->rect.normalized();
    if (auto ellipse = std::dynamic_pointer_cast<annotation::EllipseItem>(item)) return ellipse->rect.normalized();
    if (auto filter = std::dynamic_pointer_cast<annotation::FilterItem>(item)) return filter->rect.normalized();
    if (auto line = std::dynamic_pointer_cast<annotation::LineItem>(item)) return QRect(line->start, line->end).normalized();
    if (auto arrow = std::dynamic_pointer_cast<annotation::ArrowItem>(item)) return QRect(arrow->start, arrow->end).normalized();
    if (auto step = std::dynamic_pointer_cast<annotation::StepNumberItem>(item))
        return QRect(step->center.x() - step->size / 2, step->center.y() - step->size / 2, step->size, step->size);
    if (auto text = std::dynamic_pointer_cast<annotation::TextItem>(item)) return text->backgroundRect();
    if (auto path = std::dynamic_pointer_cast<annotation::PathItem>(item)) {
        if (path->points.isEmpty()) return QRect();
        int minX = path->points.first().x(), maxX = minX;
        int minY = path->points.first().y(), maxY = minY;
        for (const QPoint& p : path->points) {
            minX = std::min(minX, p.x());
            maxX = std::max(maxX, p.x());
            minY = std::min(minY, p.y());
            maxY = std::max(maxY, p.y());
        }
        return QRect(minX, minY, std::max(1, maxX - minX), std::max(1, maxY - minY));
    }
    return item->boundingRect();
}

QList<QPair<HandlePosition, QRect>> OverlayWidget::annotationHandleRects() const
{
    QList<QPair<HandlePosition, QRect>> handles;
    auto item = m_selectedAnnotation;
    if (!item) return handles;
    const QRect frame = annotationFrameRect();

    if (std::dynamic_pointer_cast<annotation::RectItem>(item)
        || std::dynamic_pointer_cast<annotation::EllipseItem>(item)
        || std::dynamic_pointer_cast<annotation::FilterItem>(item)
        || std::dynamic_pointer_cast<annotation::PathItem>(item)) {
        const HandlePosition positions[] = {
            HandlePosition::TopLeft, HandlePosition::Top, HandlePosition::TopRight,
            HandlePosition::Right, HandlePosition::BottomRight, HandlePosition::Bottom,
            HandlePosition::BottomLeft, HandlePosition::Left
        };
        for (auto pos : positions) {
            handles.append({pos, annotationHandleRect(frame, pos)});
        }
    } else if (auto line = std::dynamic_pointer_cast<annotation::LineItem>(item)) {
        handles.append({HandlePosition::TopLeft, QRect(line->start - QPoint(4, 4), QSize(8, 8))});
        handles.append({HandlePosition::BottomRight, QRect(line->end - QPoint(4, 4), QSize(8, 8))});
    } else if (auto arrow = std::dynamic_pointer_cast<annotation::ArrowItem>(item)) {
        handles.append({HandlePosition::TopLeft, QRect(arrow->start - QPoint(4, 4), QSize(8, 8))});
        handles.append({HandlePosition::BottomRight, QRect(arrow->end - QPoint(4, 4), QSize(8, 8))});
    } else if (std::dynamic_pointer_cast<annotation::StepNumberItem>(item)) {
        handles.append({HandlePosition::BottomRight, annotationHandleRect(frame, HandlePosition::BottomRight)});
    }
    return handles;
}

HandlePosition OverlayWidget::annotationHandleAt(const QPoint& globalPos) const
{
    for (const auto& handle : annotationHandleRects()) {
        if (handle.second.adjusted(-3, -3, 3, 3).contains(globalPos)) return handle.first;
    }
    return HandlePosition::None;
}

void OverlayWidget::beginAnnotationResize(HandlePosition handle)
{
    if (!m_selectedAnnotation) return;
    m_annotationResizing = true;
    m_annotationResizeHandle = handle;
    m_annotationPreRect = annotationFrameRect();
    m_annotationPrePoints.clear();
    if (auto path = std::dynamic_pointer_cast<annotation::PathItem>(m_selectedAnnotation)) {
        m_annotationPrePoints = path->points;
    }
    update();
}

void OverlayWidget::updateAnnotationResize(const QPoint& globalPos)
{
    auto item = m_selectedAnnotation;
    if (!item) return;
    bool changed = false;

    if (auto rectItem = std::dynamic_pointer_cast<annotation::RectItem>(item)) {
        const QRect rect = resizedAnnotationRect(m_annotationPreRect, m_annotationResizeHandle, globalPos);
        if (rect != rectItem->rect.normalized()) {
            rectItem->rect = rect;
            changed = true;
        }
    } else if (auto ellipse = std::dynamic_pointer_cast<annotation::EllipseItem>(item)) {
        const QRect rect = resizedAnnotationRect(m_annotationPreRect, m_annotationResizeHandle, globalPos);
        if (rect != ellipse->rect.normalized()) {
            ellipse->rect = rect;
            changed = true;
        }
    } else if (auto filter = std::dynamic_pointer_cast<annotation::FilterItem>(item)) {
        const QRect rect = resizedAnnotationRect(m_annotationPreRect, m_annotationResizeHandle, globalPos);
        if (rect != filter->rect.normalized()) {
            filter->rect = rect;
            if (m_fullDesktopImage && !m_fullDesktopImage->isNull()) {
                filter->applyFilter(*m_fullDesktopImage, m_target.dpr);
            }
            changed = true;
        }
    } else if (auto line = std::dynamic_pointer_cast<annotation::LineItem>(item)) {
        if (m_annotationResizeHandle == HandlePosition::TopLeft) line->start = globalPos;
        else line->end = globalPos;
        changed = true;
    } else if (auto arrow = std::dynamic_pointer_cast<annotation::ArrowItem>(item)) {
        if (m_annotationResizeHandle == HandlePosition::TopLeft) arrow->start = globalPos;
        else arrow->end = globalPos;
        changed = true;
    } else if (auto step = std::dynamic_pointer_cast<annotation::StepNumberItem>(item)) {
        const QRect rect = resizedAnnotationRect(m_annotationPreRect, m_annotationResizeHandle, globalPos);
        const int newSize = std::clamp(std::max(rect.width(), rect.height()), 16, 120);
        if (newSize != step->size) {
            step->size = newSize;
            changed = true;
        }
    } else if (auto path = std::dynamic_pointer_cast<annotation::PathItem>(item)) {
        if (m_annotationPreRect.width() > 0 && m_annotationPreRect.height() > 0
            && !m_annotationPrePoints.isEmpty()) {
            const QRect rect = resizedAnnotationRect(m_annotationPreRect, m_annotationResizeHandle, globalPos);
            const qreal sx = qreal(rect.width()) / m_annotationPreRect.width();
            const qreal sy = qreal(rect.height()) / m_annotationPreRect.height();
            path->points.clear();
            for (const QPoint& p : m_annotationPrePoints) {
                path->points.append(QPoint(
                    rect.left() + qRound((p.x() - m_annotationPreRect.left()) * sx),
                    rect.top() + qRound((p.y() - m_annotationPreRect.top()) * sy)));
            }
            changed = true;
        }
    }

    if (changed) m_annotationEngine->notifyItemChanged();
}

void OverlayWidget::moveSelectedAnnotation(const QPoint& globalPos)
{
    if (!m_selectedAnnotation) return;
    const QPoint delta = globalPos - m_annotationDragLastPos;
    if (delta.isNull()) return;
    m_annotationDragLastPos = globalPos;
    m_selectedAnnotation->translate(delta);
    if (auto filter = std::dynamic_pointer_cast<annotation::FilterItem>(m_selectedAnnotation)) {
        if (m_fullDesktopImage && !m_fullDesktopImage->isNull()) {
            filter->applyFilter(*m_fullDesktopImage, m_target.dpr);
        }
    }
    m_annotationEngine->notifyItemChanged();
}

void OverlayWidget::syncToolbarToSelection()
{
    auto item = m_selectedAnnotation;
    if (!item) return;

    m_annotationEngine->setColor(item->color);

    QString family = m_annotationEngine->currentFontFamily();
    int fontSize = m_annotationEngine->currentFontSize();
    int strokeWidth = m_annotationEngine->currentStrokeWidth();
    int stepSize = m_annotationEngine->currentStepSize();
    bool isBlur = m_annotationEngine->isBlur();
    int intensity = m_annotationEngine->currentFilterIntensity();

    switch (item->type) {
    case annotation::ItemType::Text:
        if (auto text = std::dynamic_pointer_cast<annotation::TextItem>(item)) {
            family = text->fontFamily;
            fontSize = text->fontSize;
            m_annotationEngine->setFontFamily(family);
            m_annotationEngine->setFontSize(fontSize);
        }
        break;
    case annotation::ItemType::Mosaic:
    case annotation::ItemType::Blur:
        if (auto filter = std::dynamic_pointer_cast<annotation::FilterItem>(item)) {
            isBlur = filter->isBlur;
            intensity = filter->intensity;
            m_annotationEngine->setIsBlur(isBlur);
            m_annotationEngine->setFilterIntensity(intensity);
        }
        break;
    case annotation::ItemType::StepNumber:
        if (auto step = std::dynamic_pointer_cast<annotation::StepNumberItem>(item)) {
            stepSize = step->size;
            m_annotationEngine->setStepSize(stepSize);
        }
        break;
    default:
        strokeWidth = item->strokeWidth;
        m_annotationEngine->setStrokeWidth(strokeWidth);
        break;
    }

    m_toolbar->showItemProperties(item->type, item->color, strokeWidth, family, fontSize,
                                  isBlur, intensity, stepSize);
}

void OverlayWidget::applySelectionColor(const QColor& color)
{
    if (!m_selectedAnnotation) return;
    m_selectedAnnotation->color = color;
    m_annotationEngine->notifyItemChanged();
}

void OverlayWidget::applySelectionStrokeWidth(int width)
{
    if (!m_selectedAnnotation) return;
    switch (m_selectedAnnotation->type) {
    case annotation::ItemType::Rectangle:
    case annotation::ItemType::Ellipse:
    case annotation::ItemType::Line:
    case annotation::ItemType::Arrow:
    case annotation::ItemType::Pen:
    case annotation::ItemType::Highlighter:
        m_selectedAnnotation->strokeWidth = width;
        m_annotationEngine->notifyItemChanged();
        break;
    default:
        break;
    }
}

void OverlayWidget::applySelectionFont(const QString& family, int size)
{
    auto text = std::dynamic_pointer_cast<annotation::TextItem>(m_selectedAnnotation);
    if (!text) return;
    text->fontFamily = family;
    text->fontSize = size;
    m_annotationEngine->notifyItemChanged();
}

void OverlayWidget::applySelectionFilter(bool isBlur, int intensity)
{
    auto filter = std::dynamic_pointer_cast<annotation::FilterItem>(m_selectedAnnotation);
    if (!filter) return;
    filter->isBlur = isBlur;
    filter->intensity = intensity;
    filter->type = isBlur ? annotation::ItemType::Blur : annotation::ItemType::Mosaic;
    if (m_fullDesktopImage && !m_fullDesktopImage->isNull()) {
        filter->applyFilter(*m_fullDesktopImage, m_target.dpr);
    }
    m_annotationEngine->notifyItemChanged();
}

void OverlayWidget::applySelectionStepSize(int size)
{
    auto step = std::dynamic_pointer_cast<annotation::StepNumberItem>(m_selectedAnnotation);
    if (!step) return;
    step->size = std::clamp(size, 16, 120);
    m_annotationEngine->notifyItemChanged();
}

void OverlayWidget::drawAnnotationSelection(QPainter& painter) const
{
    if (!m_selectedAnnotation) return;
    const QRect frame = annotationFrameRect();

    painter.save();
    painter.setRenderHint(QPainter::Antialiasing, false);
    painter.setBrush(Qt::NoBrush);
    painter.setPen(QPen(QColor(22, 119, 255, 200), 1, Qt::DashLine));
    painter.drawRect(frame.adjusted(-3, -3, 3, 3));

    painter.setPen(QPen(QColor("#1677ff"), 1.5));
    painter.setBrush(Qt::white);
    for (const auto& handle : annotationHandleRects()) {
        painter.drawRoundedRect(handle.second.adjusted(0, 0, -1, -1), 1.5, 1.5);
    }
    painter.restore();
}

void OverlayWidget::updateCursorIcon(const QPoint& pt) {
    if (!m_selectionModel->hasSelection()) {
        setCursor(Qt::CrossCursor);
        return;
    }

    auto handle = m_selectionModel->hitTestHandles(pt, 8);
    switch (handle) {
    case HandlePosition::TopLeft:
    case HandlePosition::BottomRight:
        setCursor(Qt::SizeFDiagCursor);
        break;
    case HandlePosition::TopRight:
    case HandlePosition::BottomLeft:
        setCursor(Qt::SizeBDiagCursor);
        break;
    case HandlePosition::Top:
    case HandlePosition::Bottom:
        setCursor(Qt::SizeVerCursor);
        break;
    case HandlePosition::Left:
    case HandlePosition::Right:
        setCursor(Qt::SizeHorCursor);
        break;
    default:
        if (m_selectionModel->rect().contains(pt)) {
            setCursor(Qt::SizeAllCursor);
        } else {
            setCursor(Qt::CrossCursor);
        }
        break;
    }
}

void OverlayWidget::updateToolbarPosition() {
    if (!m_selectionModel->hasSelection()) {
        m_toolbar->hide();
        return;
    }

    QRect globalSel = m_selectionModel->rect();
    QRect localSel = globalSel.translated(-m_target.logicalGeometry.topLeft());

    if (!rect().intersects(localSel)) {
        m_toolbar->hide();
        return;
    }

    m_toolbar->adjustSize();
    QSize tbSize = m_toolbar->sizeHint();
    m_toolbar->resize(tbSize);

    int tbX = localSel.right() - tbSize.width();
    int tbY = localSel.bottom() + 8;

    if (tbY + tbSize.height() > height() - 8) {
        tbY = localSel.top() - tbSize.height() - 8;
        if (tbY < 8) {
            tbY = localSel.bottom() - tbSize.height() - 8;
        }
    }
    tbX = std::clamp(tbX, 8, std::max(8, width() - tbSize.width() - 8));

    m_toolbar->move(tbX, tbY);
    m_toolbar->show();
    m_toolbar->raise();
}

void OverlayWidget::onSelectionChanged(const QRect& rect) {
    Q_UNUSED(rect);
    update();
}

void OverlayWidget::onSelectionStateChanged(SelectionState state) {
    if (state == SelectionState::Selected) {
        updateToolbarPosition();
        triggerOcrScan();
    } else {
        m_toolbar->hide();
        if (!m_selectionModel->hasSelection()) {
            clearAnnotationSelection();
        }
        if (m_textBubble) m_textBubble->hideBubble();
        m_ocrService->cancel();
        m_ocrModel.clearResult();
    }
    update();
}

void OverlayWidget::onToolSelected(annotation::ToolType tool) {
    if (tool != annotation::ToolType::None) {
        // Switching tools while the text editor is open keeps the typed text
        // (commit without auto-selecting, since the chosen tool stays active).
        if (m_textEditor && m_textEditor->isVisible()) {
            commitTextEditor(false);
        }
        clearAnnotationSelection();
    }
    m_annotationEngine->setTool(tool);
    if (tool != annotation::ToolType::None) {
        setCursor(Qt::CrossCursor);
        m_ocrModel.clearSelection();
        m_ocrModel.setHoveredIndex(-1);
        if (m_textBubble) m_textBubble->hideBubble();
    } else {
        setCursor(Qt::ArrowCursor);
    }
    update();
}

void OverlayWidget::onColorChanged(const QColor& color) {
    m_annotationEngine->setColor(color);
    applySelectionColor(color);
    if (m_textEditor && m_textEditor->isVisible()) {
        m_textEditor->setStyleSheet(QString(
            "background-color: #24242a; color: %1; border: 2px solid #1677ff; border-radius: 4px; padding: 4px 8px; font-size: %2px; font-weight: bold;"
        ).arg(color.name()).arg(m_annotationEngine->currentFontSize()));
    }
}

void OverlayWidget::onStrokeWidthChanged(int width) {
    m_annotationEngine->setStrokeWidth(width);
    applySelectionStrokeWidth(width);
}

void OverlayWidget::onTextFontChanged(const QString& family, int size) {
    m_annotationEngine->setFontFamily(family);
    m_annotationEngine->setFontSize(size);
    applySelectionFont(family, size);
    if (m_textEditor && m_textEditor->isVisible()) {
        QFont f = m_textEditor->font();
        if (!family.isEmpty()) f.setFamily(family);
        f.setPixelSize(size);
        m_textEditor->setFont(f);
        m_textEditor->setStyleSheet(QString(
            "background-color: #24242a; color: %1; border: 2px solid #1677ff; border-radius: 4px; padding: 4px 8px; font-size: %2px; font-weight: bold;"
        ).arg(m_annotationEngine->currentColor().name()).arg(size));
        m_textEditor->resize(m_textEditor->width(), std::clamp(size + 22, 34, 140));
    }
}

void OverlayWidget::onFilterParamsChanged(bool isBlur, int intensity) {
    m_annotationEngine->setIsBlur(isBlur);
    m_annotationEngine->setFilterIntensity(intensity);
    applySelectionFilter(isBlur, intensity);
}

void OverlayWidget::onStepParamsChanged(int startNumber, int size) {
    m_annotationEngine->setStepStartNumber(startNumber);
    m_annotationEngine->setStepSize(size);
    applySelectionStepSize(size);
}

void OverlayWidget::onUndo() {
    m_annotationEngine->undo();
}

void OverlayWidget::onRedo() {
    m_annotationEngine->redo();
}

QPixmap OverlayWidget::renderSelectedAreaWithAnnotations() const {
    QRect globalSel = m_selectionModel->rect();
    if (globalSel.isEmpty()) return QPixmap();

    QRect physRect(
        std::round((globalSel.x() - m_desktopGeometry.x()) * m_target.dpr),
        std::round((globalSel.y() - m_desktopGeometry.y()) * m_target.dpr),
        std::round(globalSel.width() * m_target.dpr),
        std::round(globalSel.height() * m_target.dpr)
    );

    QPixmap crop = m_fullDesktopPixmap.copy(physRect);
    crop.setDevicePixelRatio(m_target.dpr);

    QPainter painter(&crop);
    painter.setRenderHint(QPainter::Antialiasing);
    painter.setRenderHint(QPainter::SmoothPixmapTransform);
    painter.translate(-globalSel.topLeft());
    m_annotationEngine->draw(painter);

    return crop;
}

void OverlayWidget::onCopy() {
    QPixmap result = renderSelectedAreaWithAnnotations();
    if (!result.isNull()) {
        QClipboard* clipboard = QGuiApplication::clipboard();
        clipboard->setPixmap(result);
        clipboard->setImage(result.toImage());
        // This process quits right after copying; hand the image to wl-copy's
        // daemon so the selection survives the exit (see clipboard_util.cpp).
        core::persistClipboardImage(result.toImage());
    }
    emit captureCompleted();
}

void OverlayWidget::onPin() {
    QPixmap result = renderSelectedAreaWithAnnotations();
    if (!result.isNull()) {
        QRect globalSel = m_selectionModel->rect();
        if (core::App::instance()) {
            core::App::instance()->createPin(result, globalSel.topLeft());
        } else {
            new pin::PinWindow(result, globalSel.topLeft());
        }
    }
    emit captureCompleted();
}

void OverlayWidget::onLongCapture() {
    if (!m_selectionModel->hasSelection() || !m_fullDesktopImage || m_fullDesktopImage->isNull()) {
        return;
    }

    QRect globalRegion = m_selectionModel->rect();
    QRect physicalRegion(
        std::round((globalRegion.x() - m_desktopGeometry.x()) * m_target.dpr),
        std::round((globalRegion.y() - m_desktopGeometry.y()) * m_target.dpr),
        std::round(globalRegion.width() * m_target.dpr),
        std::round(globalRegion.height() * m_target.dpr)
    );
    QImage firstSegment = m_fullDesktopImage->copy(physicalRegion);
    if (firstSegment.isNull()) {
        showToast("无法读取当前选区，请重新选择区域");
        return;
    }

    emit longCaptureRequested(firstSegment, globalRegion, m_target.dpr);
}

void OverlayWidget::onSave() {
    QPixmap result = renderSelectedAreaWithAnnotations();
    if (result.isNull()) return;

    QString defaultPath = QStandardPaths::writableLocation(QStandardPaths::PicturesLocation)
        + QString("/4YShot_%1.png").arg(QDateTime::currentDateTime().toString("yyyy-MM-dd_HH-mm-ss"));

    QString filePath = QFileDialog::getSaveFileName(
        nullptr, "保存截图", defaultPath, "PNG 图像 (*.png);;JPEG 图像 (*.jpg);;WEBP 图像 (*.webp)"
    );

    if (!filePath.isEmpty()) {
        result.save(filePath, nullptr, 100);
        emit captureCompleted();
    }
}

void OverlayWidget::onOcr() {
    QPixmap result = renderSelectedAreaWithAnnotations();
    if (result.isNull()) return;

    auto* dlg = new OcrDialog(result, nullptr);
    dlg->setAttribute(Qt::WA_DeleteOnClose);
    dlg->show();
    dlg->raise();
    dlg->activateWindow();
}

void OverlayWidget::onClose() {
    if (m_textBubble) m_textBubble->hideBubble();
    emit captureCancelled();
}

void OverlayWidget::keyPressEvent(QKeyEvent* event) {
    if (m_longCaptureMode) {
        if (event->key() == Qt::Key_Escape) {
            onClose();
        } else {
            event->ignore();
        }
        return;
    }
    if (m_textEditor && m_textEditor->isVisible()) {
        if (event->key() == Qt::Key_Escape) {
            cancelTextEditor();
            return;
        }
        if (event->key() == Qt::Key_Return || event->key() == Qt::Key_Enter) {
            onCommitText();
            return;
        }
    }

    if (event->key() == Qt::Key_Escape) {
        onClose();
    } else if (event->key() == Qt::Key_Return || event->key() == Qt::Key_Enter) {
        if (m_selectionModel->hasSelection()) {
            onCopy();
        }
    } else if (event->matches(QKeySequence::Copy)) {
        if (m_ocrModel.hasSelection()) {
            QString textToCopy = getSelectedOcrText();
            QGuiApplication::clipboard()->setText(textToCopy);
            QString previewSnippet = textToCopy.left(18);
            if (textToCopy.length() > 18) previewSnippet += "...";
            showToast(QString("已复制文本：%1").arg(previewSnippet));
            return;
        } else if (m_selectionModel->hasSelection()) {
            onCopy();
        }
    } else if (event->matches(QKeySequence::Save)) {
        if (m_selectionModel->hasSelection()) {
            onSave();
        }
    } else if (event->matches(QKeySequence::Undo)) {
        onUndo();
    } else if (event->matches(QKeySequence::Redo)) {
        onRedo();
    } else if (m_selectedAnnotation
               && (event->key() == Qt::Key_Delete || event->key() == Qt::Key_Backspace)) {
        deleteSelectedAnnotation();
    } else if (m_selectedAnnotation
               && (event->key() == Qt::Key_Left || event->key() == Qt::Key_Right
                   || event->key() == Qt::Key_Up || event->key() == Qt::Key_Down)) {
        const int step = (event->modifiers() & Qt::ShiftModifier) ? 10 : 1;
        QPoint delta;
        switch (event->key()) {
        case Qt::Key_Left:  delta = QPoint(-step, 0); break;
        case Qt::Key_Right: delta = QPoint(step, 0); break;
        case Qt::Key_Up:    delta = QPoint(0, -step); break;
        case Qt::Key_Down:  delta = QPoint(0, step); break;
        default: break;
        }
        m_selectedAnnotation->translate(delta);
        if (auto filter = std::dynamic_pointer_cast<annotation::FilterItem>(m_selectedAnnotation)) {
            if (m_fullDesktopImage && !m_fullDesktopImage->isNull()) {
                filter->applyFilter(*m_fullDesktopImage, m_target.dpr);
            }
        }
        m_annotationEngine->notifyItemChanged();
    } else if (event->key() == Qt::Key_C && !(event->modifiers() & Qt::ControlModifier)) {
        if (m_magnifier) {
            QGuiApplication::clipboard()->setText(m_magnifier->hexColor());
        }
    } else if (event->key() == Qt::Key_F3) {
        onPin();
    } else if (event->key() == Qt::Key_R) {
        m_toolbar->setSelectedTool(annotation::ToolType::Rectangle);
    } else if (event->key() == Qt::Key_E) {
        m_toolbar->setSelectedTool(annotation::ToolType::Ellipse);
    } else if (event->key() == Qt::Key_A) {
        m_toolbar->setSelectedTool(annotation::ToolType::Arrow);
    } else if (event->key() == Qt::Key_L) {
        m_toolbar->setSelectedTool(annotation::ToolType::Line);
    } else if (event->key() == Qt::Key_P) {
        m_toolbar->setSelectedTool(annotation::ToolType::Pen);
    } else if (event->key() == Qt::Key_H) {
        m_toolbar->setSelectedTool(annotation::ToolType::Highlighter);
    } else if (event->key() == Qt::Key_N) {
        m_toolbar->setSelectedTool(annotation::ToolType::StepNumber);
    } else if (event->key() == Qt::Key_T) {
        m_toolbar->setSelectedTool(annotation::ToolType::Text);
    } else if (event->key() == Qt::Key_M) {
        m_toolbar->setSelectedTool(annotation::ToolType::Mosaic);
    } else {
        QWidget::keyPressEvent(event);
    }
}

} // namespace fouryshot::ui
