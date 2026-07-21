// SPDX-FileCopyrightText: 2024 - 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#include "screenshotportal.h"

#include "dbushelpers.h"
#include "loggings.h"
#include "pipewireutils.h"
#include "portalwaylandcontext.h"
#include "protocols/common.h"
#include "protocols/screencopy.h"
#include "protocols/treelandcapture.h"
#include "request2.h"
#include "screenshotimage.h"

#include <QDBusArgument>
#include <QDBusConnection>
#include <QDBusMetaType>
#include <QDateTime>
#include <QDir>
#include <QFutureWatcher>
#include <QGuiApplication>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QPainter>
#include <QPointer>
#include <QScreen>
#include <QStandardPaths>
#include <QTemporaryFile>
#include <QTimer>
#include <QUrl>
#include <QWidget>
#include <QtConcurrent/QtConcurrentRun>

#include <private/qwaylanddisplay_p.h>
#include <private/qwaylandscreen_p.h>

#include <algorithm>
#include <memory>
#include <utility>

struct ColorRGB
{
    double r = 0.0;
    double g = 0.0;
    double b = 0.0;
};

Q_DECLARE_METATYPE(ColorRGB)

QDBusArgument &operator<<(QDBusArgument &argument, const ColorRGB &color)
{
    argument.beginStructure();
    argument << color.r << color.g << color.b;
    argument.endStructure();
    return argument;
}

const QDBusArgument &operator>>(const QDBusArgument &argument, ColorRGB &color)
{
    argument.beginStructure();
    argument >> color.r >> color.g >> color.b;
    argument.endStructure();
    return argument;
}

namespace
{

constexpr int CaptureTimeoutMs = 10000;
constexpr int ColorPickTimeoutMs = 60000;

struct CapturedOutput
{
    QPointer<QScreen> screen;
    QRect logicalGeometry;
    QImage image;
    QString name;
};

QString saveScreenshot(const QImage &image)
{
    if (image.isNull()) {
        return {};
    }

    const QString picturesPath = QStandardPaths::writableLocation(QStandardPaths::PicturesLocation);
    if (picturesPath.isEmpty()) {
        qCWarning(SCREESHOT) << "No writable Pictures location is available";
        return {};
    }

    QDir picturesDir(picturesPath);
    if (!picturesDir.exists() && !picturesDir.mkpath(QStringLiteral("."))) {
        qCWarning(SCREESHOT) << "Failed to create Pictures directory" << picturesPath;
        return {};
    }

    const QString timestamp = QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd_HHmmss_zzz"));
    QTemporaryFile file(picturesDir.filePath(
            QStringLiteral("Screenshot_%1_XXXXXX.png").arg(timestamp)));
    if (!file.open()) {
        qCWarning(SCREESHOT) << "Failed to create screenshot file in" << picturesPath
                             << file.errorString();
        return {};
    }
    if (!image.save(&file, "PNG") || !file.flush()) {
        qCWarning(SCREESHOT) << "Failed to save screenshot" << file.errorString();
        return {};
    }

    file.setAutoRemove(false);
    return file.fileName();
}

PortalResponse::Response responseFromSourceFailure(uint32_t reason)
{
    using CaptureContext = QtWayland::treeland_capture_context_v1;
    return reason == CaptureContext::source_failure_user_cancel
            ? PortalResponse::Cancelled
            : PortalResponse::OtherError;
}

class OutputCapture final : public QObject
{
public:
    using Complete = std::function<void(QList<CapturedOutput>)>;
    using Failed = std::function<void(QString)>;

    OutputCapture(PortalWaylandContext *context,
                  const QList<QtWaylandClient::QWaylandScreen *> &screens,
                  Complete complete,
                  Failed failed,
                  QObject *parent = nullptr)
        : QObject(parent)
        , m_context(context)
        , m_screens(screens)
        , m_complete(std::move(complete))
        , m_failed(std::move(failed))
    {
        m_timeout.setSingleShot(true);
        connect(&m_timeout, &QTimer::timeout, this, [this] {
            fail(QStringLiteral("Screenshot capture timed out"));
        });
    }

    void start()
    {
        auto manager = m_context ? m_context->screenCopyManager() : nullptr;
        if (!manager || !manager->isActive()) {
            fail(QStringLiteral("Screen copy manager is not active"));
            return;
        }

        auto display = waylandDisplay();
        if (!display || m_screens.isEmpty()) {
            fail(QStringLiteral("No Wayland outputs are available"));
            return;
        }

        m_pendingFrames = m_screens.size();
        m_outputs.reserve(m_screens.size());
        m_timeout.start(CaptureTimeoutMs);

        for (auto *screen : std::as_const(m_screens)) {
            auto capture = std::make_shared<ScreenCapture>();
            capture->screen = screen->screen();
            capture->name = screen->name();
            // QWaylandScreen::geometry() is the compositor logical geometry;
            // the screencopy buffer is in physical pixels.  Their ratio is the
            // effective integer/fractional scale used during composition.
            capture->logicalGeometry = screen->geometry();
            capture->waitForBufferDone = manager->version() >= 3;

            auto frame = manager->captureOutput(false, screen->output());
            if (!frame || !frame->isInitialized()) {
                fail(QStringLiteral("Failed to create screencopy frame for %1")
                             .arg(capture->name));
                return;
            }
            capture->frame.reset(frame.data());
            m_outputs.append(capture);

            connect(capture->frame.get(), &ScreenCopyFrame::buffer, this,
                    [this, capture, display](uint32_t format,
                                             uint32_t width,
                                             uint32_t height,
                                             uint32_t stride) {
                if (m_finished || capture->finished || capture->buffer) {
                    return;
                }
                if (!isSafeShmBufferLayout(width, height, stride)) {
                    fail(QStringLiteral("Unsupported screencopy buffer for %1")
                                 .arg(capture->name));
                    return;
                }

                const QImage::Format imageFormat = QtWaylandClient::QWaylandShm::formatFrom(
                        static_cast<::wl_shm_format>(format));
                if (imageFormat == QImage::Format_Invalid) {
                    fail(QStringLiteral("Unsupported screencopy pixel format for %1")
                                 .arg(capture->name));
                    return;
                }

                capture->buffer = std::make_unique<QtWaylandClient::QWaylandShmBuffer>(
                        display,
                        QSize(static_cast<int>(width), static_cast<int>(height)),
                        imageFormat);
                if (!capture->buffer->buffer() || !capture->buffer->image()
                    || capture->buffer->image()->isNull()) {
                    capture->buffer.reset();
                    fail(QStringLiteral("Failed to allocate screencopy buffer for %1")
                                 .arg(capture->name));
                    return;
                }

                if (!capture->waitForBufferDone) {
                    capture->bufferReady = true;
                    maybeCopyAll();
                }
            });
            connect(capture->frame.get(), &ScreenCopyFrame::bufferDone, this,
                    [this, capture] {
                if (m_finished || capture->finished || capture->copyRequested) {
                    return;
                }
                if (!capture->buffer || !capture->buffer->buffer()) {
                    fail(QStringLiteral("No usable screencopy buffer for %1")
                                 .arg(capture->name));
                    return;
                }
                capture->bufferReady = true;
                maybeCopyAll();
            });
            connect(capture->frame.get(), &ScreenCopyFrame::frameFlags, this,
                    [capture](uint32_t flags) {
                capture->flags = flags;
            });
            connect(capture->frame.get(), &ScreenCopyFrame::ready, this,
                    [this, capture](uint32_t, uint32_t, uint32_t) {
                if (m_finished || capture->finished) {
                    return;
                }
                capture->finished = true;

                const QImage *image = capture->buffer ? capture->buffer->image() : nullptr;
                if (!image || image->isNull()) {
                    fail(QStringLiteral("Screencopy returned an invalid image for %1")
                                 .arg(capture->name));
                    return;
                }

                const bool yInverted =
                        (capture->flags
                         & static_cast<uint32_t>(
                                 QtWayland::zwlr_screencopy_frame_v1::flags_y_invert))
                        != 0;
                int transform = capture->screen
                        ? PipeWireutils::wlOutputTransformFromQscreen(
                                  capture->screen.data())
                        : -1;
                if (transform < 0) {
                    qCWarning(SCREESHOT) << "Unknown output orientation for"
                                         << capture->name << "; assuming normal";
                    transform = QtWayland::wl_output::transform_normal;
                }

                capture->image = ScreenshotImage::normalizeOutput(
                        *image, transform, yInverted);
                if (capture->image.isNull()) {
                    fail(QStringLiteral("Failed to normalize screencopy image for %1")
                                 .arg(capture->name));
                    return;
                }

                if (--m_pendingFrames == 0) {
                    finishSuccess();
                }
            });
            connect(capture->frame.get(), &ScreenCopyFrame::failed, this,
                    [this, capture] {
                fail(QStringLiteral("Screencopy failed for %1").arg(capture->name));
            });
        }
    }

private:
    struct ScreenCapture
    {
        QPointer<QScreen> screen;
        QString name;
        QRect logicalGeometry;
        std::unique_ptr<QtWaylandClient::QWaylandShmBuffer> buffer;
        std::unique_ptr<ScreenCopyFrame> frame;
        QImage image;
        uint32_t flags = 0;
        bool waitForBufferDone = false;
        bool bufferReady = false;
        bool copyRequested = false;
        bool finished = false;
    };

    void maybeCopyAll()
    {
        if (m_finished || m_copyStarted) {
            return;
        }
        for (const auto &capture : std::as_const(m_outputs)) {
            if (!capture->bufferReady) {
                return;
            }
        }

        m_copyStarted = true;
        for (const auto &capture : std::as_const(m_outputs)) {
            if (!capture->frame || !capture->buffer
                || !capture->buffer->buffer()) {
                fail(QStringLiteral("Screencopy buffer disappeared before copy"));
                return;
            }
            capture->copyRequested = true;
            capture->frame->copy(capture->buffer->buffer());
        }
    }

    void finishSuccess()
    {
        if (m_finished) {
            return;
        }
        m_finished = true;
        m_timeout.stop();

        QList<CapturedOutput> outputs;
        outputs.reserve(m_outputs.size());
        for (const auto &capture : std::as_const(m_outputs)) {
            outputs.append({capture->screen,
                            capture->logicalGeometry,
                            capture->image,
                            capture->name});
        }

        auto complete = std::move(m_complete);
        if (complete) {
            complete(std::move(outputs));
        }
    }

    void fail(const QString &error)
    {
        if (m_finished) {
            return;
        }
        m_finished = true;
        m_timeout.stop();
        qCWarning(SCREESHOT) << error;

        auto failed = std::move(m_failed);
        if (failed) {
            failed(error);
        }
    }

    PortalWaylandContext *m_context = nullptr;
    QList<QtWaylandClient::QWaylandScreen *> m_screens;
    QList<std::shared_ptr<ScreenCapture>> m_outputs;
    Complete m_complete;
    Failed m_failed;
    QTimer m_timeout;
    qsizetype m_pendingFrames = 0;
    bool m_copyStarted = false;
    bool m_finished = false;
};

struct ScreenshotJobResult
{
    bool ok = false;
    QString filePath;
    QString error;
};

ScreenshotJobResult composeAndSave(QList<ScreenshotImage::Output> outputs)
{
    QString error;
    const QImage image = ScreenshotImage::composeOutputs(outputs, &error);
    if (image.isNull()) {
        return {false, {}, error.isEmpty()
                ? QStringLiteral("Failed to compose screenshot")
                : error};
    }

    const QString filePath = saveScreenshot(image);
    if (filePath.isEmpty()) {
        return {false, {}, QStringLiteral("Failed to save screenshot")};
    }
    return {true, filePath, {}};
}

class ScreenshotOperation final : public QObject
{
public:
    ScreenshotOperation(PortalWaylandContext *context,
                        const QDBusObjectPath &handle,
                        const QDBusMessage &message,
                        bool interactive,
                        QObject *parent)
        : QObject(parent)
        , m_context(context)
        , m_message(message)
        , m_interactive(interactive)
        , m_request(new Request2(handle, this, QStringLiteral("Screenshot")))
    {
        m_captureTimeout.setSingleShot(true);
        connect(&m_captureTimeout, &QTimer::timeout, this, [this] {
            qCWarning(SCREESHOT) << "Screenshot capture timed out";
            finish(PortalResponse::OtherError);
        });
        connect(m_request, &Request2::closeRequested, this, [this] {
            finish(PortalResponse::Cancelled);
        });
    }

    ~ScreenshotOperation() override
    {
        releaseInteractiveContext();
    }

    void start()
    {
        if (!m_request->isRegistered()) {
            finish(PortalResponse::OtherError);
            return;
        }

        if (m_interactive) {
            startInteractiveCapture();
        } else {
            startFullscreenCapture();
        }
    }

private:
    void startFullscreenCapture()
    {
        auto display = waylandDisplay();
        const auto screens = display
                ? display->screens()
                : QList<QtWaylandClient::QWaylandScreen *>();
        if (screens.isEmpty()) {
            qCWarning(SCREESHOT) << "No Wayland outputs are available";
            finish(PortalResponse::OtherError);
            return;
        }

        m_outputCapture = new OutputCapture(
                m_context,
                screens,
                [this](QList<CapturedOutput> outputs) {
            m_outputCapture.clear();
            startComposition(std::move(outputs));
        },
                [this](const QString &) {
            finish(PortalResponse::OtherError);
        },
                this);
        m_outputCapture->start();
    }

    void startComposition(QList<CapturedOutput> captured)
    {
        if (m_finished) {
            return;
        }

        QList<ScreenshotImage::Output> outputs;
        outputs.reserve(captured.size());
        for (const CapturedOutput &output : std::as_const(captured)) {
            if (output.image.isNull()) {
                finish(PortalResponse::OtherError);
                return;
            }
            // The capture objects die with this operation.  Give the worker
            // its own image references so closing the request mid-encode can
            // never free pixels underneath QImage::save().
            outputs.append({output.logicalGeometry, output.image.copy(), output.name});
        }

        auto *watcher = new QFutureWatcher<ScreenshotJobResult>(this);
        connect(watcher, &QFutureWatcher<ScreenshotJobResult>::finished, this,
                [this, watcher] {
            const ScreenshotJobResult result = watcher->result();
            watcher->deleteLater();
            if (m_finished) {
                return;
            }
            if (!result.ok) {
                qCWarning(SCREESHOT) << "Failed to compose or save screenshot:"
                                     << result.error;
                finish(PortalResponse::OtherError);
                return;
            }

            QVariantMap results;
            results.insert(QStringLiteral("uri"),
                           QUrl::fromLocalFile(result.filePath)
                                   .toString(QUrl::FullyEncoded));
            finish(PortalResponse::Success, results);
        });
        watcher->setFuture(QtConcurrent::run([outputs = std::move(outputs)] {
            return composeAndSave(outputs);
        }));
    }

    void finishWithImage(const QImage &image)
    {
        if (m_finished) {
            return;
        }
        if (image.isNull()) {
            finish(PortalResponse::OtherError);
            return;
        }

        // Interactive capture uses a QWaylandShmBuffer-owned image.  The
        // worker must not observe that buffer after releaseInteractiveContext.
        const QImage ownedImage = image.copy();
        auto *watcher = new QFutureWatcher<QString>(this);
        connect(watcher, &QFutureWatcher<QString>::finished, this,
                [this, watcher] {
            const QString filePath = watcher->result();
            watcher->deleteLater();
            if (m_finished) {
                return;
            }
            if (filePath.isEmpty()) {
                finish(PortalResponse::OtherError);
                return;
            }

            QVariantMap results;
            results.insert(QStringLiteral("uri"),
                           QUrl::fromLocalFile(filePath)
                                   .toString(QUrl::FullyEncoded));
            finish(PortalResponse::Success, results);
        });
        watcher->setFuture(QtConcurrent::run([ownedImage] {
            return saveScreenshot(ownedImage);
        }));
    }

    void startInteractiveCapture()
    {
        m_captureManager = m_context ? m_context->treelandCaptureManager() : nullptr;
        if (!m_captureManager || !m_captureManager->isActive()) {
            qCWarning(SCREESHOT) << "Treeland capture manager is not active";
            finish(PortalResponse::OtherError);
            return;
        }

        m_captureContext = m_captureManager->getContext();
        if (!m_captureContext || !m_captureContext->isInitialized()) {
            finish(PortalResponse::OtherError);
            return;
        }

        connect(m_captureManager, &TreeLandCaptureManager::activeChanged, this, [this] {
            if (!m_captureManager || !m_captureManager->isActive()) {
                finish(PortalResponse::OtherError);
            }
        });
        connect(m_captureContext, &TreeLandCaptureContext::sourceReady, this,
                [this](const QRect &, uint32_t) {
            startInteractiveFrame();
        });
        connect(m_captureContext, &TreeLandCaptureContext::sourceFailed, this,
                [this](uint32_t reason) {
            qCWarning(SCREESHOT) << "Treeland source selection failed with reason" << reason;
            finish(responseFromSourceFailure(reason));
        });

        m_captureContext->selectSource(
                static_cast<uint32_t>(
                        QtWayland::treeland_capture_context_v1::source_type_output)
                        | static_cast<uint32_t>(
                                QtWayland::treeland_capture_context_v1::source_type_window)
                        | static_cast<uint32_t>(
                                QtWayland::treeland_capture_context_v1::source_type_region),
                true,
                false,
                nullptr);
    }

    void startInteractiveFrame()
    {
        if (m_finished || m_interactiveFrameStarted || !m_captureContext) {
            return;
        }
        m_interactiveFrameStarted = true;
        auto frame = m_captureContext->frame();
        if (!frame || !frame->isInitialized()) {
            finish(PortalResponse::OtherError);
            return;
        }

        connect(frame, &TreeLandCaptureFrame::ready, this, [this](const QImage &image) {
            if (image.isNull()) {
                finish(PortalResponse::OtherError);
                return;
            }
            finishWithImage(image);
        });
        connect(frame, &TreeLandCaptureFrame::failed, this, [this] {
            finish(PortalResponse::OtherError);
        });
        m_captureTimeout.start(CaptureTimeoutMs);
    }

    void releaseInteractiveContext()
    {
        if (m_captureManager && m_captureContext) {
            m_captureManager->releaseCaptureContext(m_captureContext);
        }
        m_captureContext.clear();
        m_captureManager.clear();
    }

    void finish(PortalResponse::Response response, const QVariantMap &results = {})
    {
        if (m_finished) {
            return;
        }
        m_finished = true;
        m_captureTimeout.stop();
        releaseInteractiveContext();

        if (m_request) {
            m_request->unregister();
        }
        const QDBusMessage reply = m_message.createReply(
                QVariantList{QVariant::fromValue(uint(response)), results});
        if (!QDBusConnection::sessionBus().send(reply)) {
            qCWarning(SCREESHOT) << "Failed to send screenshot response";
        }
        if (m_request) {
            m_request->deleteLater();
        }
        deleteLater();
    }

    PortalWaylandContext *m_context = nullptr;
    QDBusMessage m_message;
    bool m_interactive = false;
    bool m_interactiveFrameStarted = false;
    bool m_finished = false;
    QPointer<Request2> m_request;
    QTimer m_captureTimeout;
    QPointer<OutputCapture> m_outputCapture;
    QPointer<TreeLandCaptureManager> m_captureManager;
    QPointer<TreeLandCaptureContext> m_captureContext;
};

class ColorPickerOverlay final : public QWidget
{
public:
    using Picked = std::function<void(bool accepted, const QColor &color)>;

    ColorPickerOverlay(QScreen *screen,
                       const QImage &image,
                       const QRect &logicalGeometry,
                       Picked picked)
        : QWidget(nullptr)
        , m_image(image)
        , m_picked(std::move(picked))
    {
        setWindowFlags(Qt::FramelessWindowHint | Qt::WindowStaysOnTopHint);
        setAttribute(Qt::WA_DeleteOnClose, false);
        setCursor(Qt::CrossCursor);
        setMouseTracking(true);
        setFocusPolicy(Qt::StrongFocus);
        setToolTip(tr("Click to pick a color, Escape to cancel"));

        if (screen) {
            setScreen(screen);
            setGeometry(screen->geometry());
        } else {
            setGeometry(logicalGeometry);
        }
    }

    void showOverlay()
    {
        showFullScreen();
        raise();
        activateWindow();
        setFocus(Qt::OtherFocusReason);
    }

    void dismiss()
    {
        m_dismissed = true;
        hide();
        close();
        deleteLater();
    }

protected:
    void paintEvent(QPaintEvent *) override
    {
        QPainter painter(this);
        painter.fillRect(rect(), Qt::black);
        if (!m_image.isNull()) {
            painter.drawImage(rect(), m_image);
        }

        if (!m_cursorVisible) {
            return;
        }

        const QColor outline = m_image.isNull()
                ? QColor(Qt::white)
                : m_image.pixelColor(samplePosition(m_cursor));
        const QColor lineColor = outline.lightnessF() > 0.5
                ? QColor(0, 0, 0, 220)
                : QColor(255, 255, 255, 220);

        painter.setPen(QPen(QColor(255, 255, 255, 160), 3));
        painter.drawLine(0, m_cursor.y(), width(), m_cursor.y());
        painter.drawLine(m_cursor.x(), 0, m_cursor.x(), height());
        painter.setPen(QPen(lineColor, 1));
        painter.drawLine(0, m_cursor.y(), width(), m_cursor.y());
        painter.drawLine(m_cursor.x(), 0, m_cursor.x(), height());
    }

    void mouseMoveEvent(QMouseEvent *event) override
    {
        m_cursor = event->position().toPoint();
        m_cursorVisible = true;
        update();
    }

    void leaveEvent(QEvent *event) override
    {
        m_cursorVisible = false;
        update();
        QWidget::leaveEvent(event);
    }

    void mousePressEvent(QMouseEvent *event) override
    {
        if (event->button() != Qt::LeftButton || m_image.isNull()) {
            return;
        }
        m_cursor = event->position().toPoint();
        finish(true, m_image.pixelColor(samplePosition(m_cursor)));
    }

    void keyPressEvent(QKeyEvent *event) override
    {
        if (event->key() == Qt::Key_Escape) {
            finish(false, {});
            return;
        }
        QWidget::keyPressEvent(event);
    }

    void closeEvent(QCloseEvent *event) override
    {
        if (!m_finished && !m_dismissed) {
            finish(false, {});
        }
        QWidget::closeEvent(event);
    }

private:
    QPoint samplePosition(const QPoint &position) const
    {
        if (m_image.isNull()) {
            return {};
        }
        // The overlay is in logical window coordinates while the captured
        // image is in physical pixels.  This mapping is scale-agnostic and
        // therefore covers both integer (2x) and fractional (1.25x/1.5x/1.75x)
        // output scales, including a compositor that rounds the final size.
        const int x = std::clamp(
                position.x() * m_image.width() / std::max(1, width()),
                0,
                m_image.width() - 1);
        const int y = std::clamp(
                position.y() * m_image.height() / std::max(1, height()),
                0,
                m_image.height() - 1);
        return {x, y};
    }

    void finish(bool accepted, const QColor &color)
    {
        if (m_finished) {
            return;
        }
        m_finished = true;
        auto picked = std::move(m_picked);
        hide();
        close();
        deleteLater();
        if (picked) {
            picked(accepted, color);
        }
    }

    QImage m_image;
    Picked m_picked;
    QPoint m_cursor;
    bool m_cursorVisible = false;
    bool m_finished = false;
    bool m_dismissed = false;
};

class ColorPickerOperation final : public QObject
{
public:
    ColorPickerOperation(PortalWaylandContext *context,
                         const QDBusObjectPath &handle,
                         const QDBusMessage &message,
                         QObject *parent)
        : QObject(parent)
        , m_context(context)
        , m_message(message)
        , m_request(new Request2(handle, this, QStringLiteral("PickColor")))
    {
        m_timeout.setSingleShot(true);
        connect(&m_timeout, &QTimer::timeout, this, [this] {
            qCWarning(SCREESHOT) << "Color picker timed out";
            finish(PortalResponse::OtherError);
        });
        connect(m_request, &Request2::closeRequested, this, [this] {
            finish(PortalResponse::Cancelled);
        });
    }

    ~ColorPickerOperation() override
    {
        for (const QPointer<ColorPickerOverlay> &overlay : std::as_const(m_overlays)) {
            if (overlay) {
                overlay->dismiss();
            }
        }
        m_overlays.clear();
    }

    void start()
    {
        if (!m_request->isRegistered()) {
            finish(PortalResponse::OtherError);
            return;
        }

        auto display = waylandDisplay();
        const auto screens = display
                ? display->screens()
                : QList<QtWaylandClient::QWaylandScreen *>();
        if (screens.isEmpty()) {
            finish(PortalResponse::OtherError);
            return;
        }

        m_timeout.start(ColorPickTimeoutMs);
        m_outputCapture = new OutputCapture(
                m_context,
                screens,
                [this](QList<CapturedOutput> outputs) {
            m_outputCapture.clear();
            showOverlays(std::move(outputs));
        },
                [this](const QString &) {
            finish(PortalResponse::OtherError);
        },
                this);
        m_outputCapture->start();
    }

private:
    void showOverlays(QList<CapturedOutput> outputs)
    {
        if (m_finished) {
            return;
        }

        for (const CapturedOutput &output : std::as_const(outputs)) {
            if (!output.screen || output.image.isNull()) {
                continue;
            }
            auto *overlay = new ColorPickerOverlay(
                    output.screen,
                    output.image,
                    output.logicalGeometry,
                    [this](bool accepted, const QColor &color) {
                onPicked(accepted, color);
            });
            m_overlays.append(overlay);
            overlay->showOverlay();
        }

        if (m_overlays.isEmpty()) {
            finish(PortalResponse::OtherError);
        }
    }

    void onPicked(bool accepted, const QColor &color)
    {
        if (m_finished) {
            return;
        }
        if (!accepted) {
            finish(PortalResponse::Cancelled);
            return;
        }

        QVariantMap results;
        results.insert(QStringLiteral("color"),
                       QVariant::fromValue(ColorRGB{color.redF(),
                                                    color.greenF(),
                                                    color.blueF()}));
        finish(PortalResponse::Success, results);
    }

    void finish(PortalResponse::Response response, const QVariantMap &results = {})
    {
        if (m_finished) {
            return;
        }
        m_finished = true;
        m_timeout.stop();

        const auto overlays = m_overlays;
        m_overlays.clear();
        for (const QPointer<ColorPickerOverlay> &overlay : overlays) {
            if (overlay) {
                overlay->dismiss();
            }
        }

        if (m_request) {
            m_request->unregister();
        }
        const QDBusMessage reply = m_message.createReply(
                QVariantList{QVariant::fromValue(uint(response)), results});
        if (!QDBusConnection::sessionBus().send(reply)) {
            qCWarning(SCREESHOT) << "Failed to send color picker response";
        }
        if (m_request) {
            m_request->deleteLater();
        }
        deleteLater();
    }

    PortalWaylandContext *m_context = nullptr;
    QDBusMessage m_message;
    QPointer<Request2> m_request;
    QTimer m_timeout;
    QPointer<OutputCapture> m_outputCapture;
    QList<QPointer<ColorPickerOverlay>> m_overlays;
    bool m_finished = false;
};

}

ScreenshotPortalWayland::ScreenshotPortalWayland(PortalWaylandContext *context)
    : AbstractWaylandPortal(context)
{
    qDBusRegisterMetaType<ColorRGB>();
}

void ScreenshotPortalWayland::PickColor(const QDBusObjectPath &handle,
                                        const QString &app_id,
                                        const QString &parent_window,
                                        const QVariantMap &options,
                                        const QDBusMessage &message,
                                        uint &replyResponse,
                                        QVariantMap &replyResults)
{
    Q_UNUSED(app_id)
    Q_UNUSED(parent_window)
    Q_UNUSED(options)
    Q_UNUSED(replyResponse)
    Q_UNUSED(replyResults)

    message.setDelayedReply(true);
    auto operation = new ColorPickerOperation(context(), handle, message, this);
    QTimer::singleShot(0, operation, [operation] {
        operation->start();
    });
}

void ScreenshotPortalWayland::Screenshot(const QDBusObjectPath &handle,
                                         const QString &app_id,
                                         const QString &parent_window,
                                         const QVariantMap &options,
                                         const QDBusMessage &message,
                                         uint &replyResponse,
                                         QVariantMap &replyResults)
{
    Q_UNUSED(app_id)
    Q_UNUSED(parent_window)
    Q_UNUSED(replyResponse)
    Q_UNUSED(replyResults)

    message.setDelayedReply(true);
    const bool interactive = options.value(QStringLiteral("interactive"), false).toBool();
    auto operation = new ScreenshotOperation(context(), handle, message, interactive, this);
    QTimer::singleShot(0, operation, [operation] {
        operation->start();
    });
}
