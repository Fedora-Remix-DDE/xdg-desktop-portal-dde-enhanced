// SPDX-FileCopyrightText: 2025 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#include "screencastportal.h"
#include "loggings.h"
#include "remotedesktopsession.h"
#include "screencastchooser.h"
#include "request2.h"
#include "utils.h"
#include "restoredata.h"
#include "screenlistmodel.h"
#include "amhelper.h"

#include <QDBusConnection>
#include <QDBusVariant>
#include <QDataStream>
#include <QGuiApplication>
#include <QIODevice>
#include <QMetaObject>
#include <QPointer>
#include <QScreen>
#include <QTimer>

#include <algorithm>
#include <utility>

namespace {
constexpr auto ApplicationNameProperty = "xdp-application-name";
constexpr int WindowWithdrawalGracePeriodMs = 500;
constexpr int StartTimeoutMs = 15000;
constexpr int MaxRestoreDataBytes = 256 * 1024;

bool readRestoreData(const QVariant &value, RestoreData *restoreData, QString *error)
{
    if (!restoreData) {
        return false;
    }

    // SelectSources converts the incoming QDBusArgument into an owned
    // RestoreData immediately; its QDBusArgument is only valid while the
    // incoming D-Bus message is alive.  Keeping a view into that message and
    // reading it in Start is a use-after-free.
    if (value.metaType() == QMetaType::fromType<RestoreData>()) {
        *restoreData = value.value<RestoreData>();
        return true;
    }

    if (value.metaType() != QMetaType::fromType<QDBusArgument>()) {
        if (error) {
            *error = QStringLiteral("restore_data has an unexpected D-Bus type");
        }
        return false;
    }

    const QDBusArgument argument = value.value<QDBusArgument>();
    argument.beginStructure();
    QString session;
    quint32 version = 0;
    QDBusVariant payloadVariant;
    argument >> session >> version >> payloadVariant;
    argument.endStructure();

    QByteArray serialized = payloadVariant.variant().toByteArray();
    if (serialized.size() > MaxRestoreDataBytes) {
        if (error) {
            *error = QStringLiteral("restore_data payload is too large");
        }
        return false;
    }

    QVariantMap payload;
    QDataStream stream(&serialized, QIODevice::ReadOnly);
    stream >> payload;
    if (stream.status() != QDataStream::Ok) {
        if (error) {
            *error = QStringLiteral("restore_data payload could not be decoded");
        }
        return false;
    }

    restoreData->session = session;
    restoreData->version = version;
    restoreData->payload = std::move(payload);
    return true;
}
}

ScreencastPortalWayland::ScreencastPortalWayland(PortalWaylandContext *context)
    : AbstractWaylandPortal(context)
    , m_tray(new QSystemTrayIcon(QIcon::fromTheme("portal-screencast"), this))
{
    m_tray->setContextMenu(&m_menu);
    globalIntergration->init();
}

ScreencastPortalWayland::~ScreencastPortalWayland()
{
}

uint ScreencastPortalWayland::AvailableSourceTypes() const
{
    uint sourceTypes = 0;
    if (globalIntergration->isOutputStreamingAvailable()) {
        sourceTypes |= PortalCommon::Monitor;
    }
    if (globalIntergration->isToplevelStreamingAvailable()) {
        sourceTypes |= PortalCommon::Window;
    }
    return sourceTypes;
}

uint ScreencastPortalWayland::AvailableCursorModes() const
{
    return PortalCommon::Hidden |
            PortalCommon::Embedded;
}

uint ScreencastPortalWayland::CreateSession(const QDBusObjectPath &handle,
                                            const QDBusObjectPath &session_handle,
                                            const QString &app_id,
                                            const QVariantMap &options,
                                            QVariantMap &results)
{
    Q_UNUSED(results)

    qCDebug(SCREENCAST) << "CreateSession called with parameters:";
    qCDebug(SCREENCAST) << "    handle: " << handle.path();
    qCDebug(SCREENCAST) << "    session_handle: " << session_handle.path();
    qCDebug(SCREENCAST) << "    app_id: " << app_id;
    qCDebug(SCREENCAST) << "    options keys: " << options.keys();

    if (!globalIntergration->isStreamingAvailable()) {
        qCWarning(SCREENCAST) << "xdpw: SHM image-copy capture is unavailable";
        return PortalResponse::OtherError;
    }

    Session *session = Session::createSession(this, Session::ScreenCast, app_id, session_handle.path());

    if (!session) {
        return PortalResponse::OtherError;
    }

    ScreenCastSession *screenCastSession = qobject_cast<ScreenCastSession *>(session);
    if (!screenCastSession) {
        qCCritical(SCREENCAST) << "Created session has an unexpected type"
                               << session_handle.path();
        session->close();
        return PortalResponse::OtherError;
    }

    connect(screenCastSession, &Session::closed, [screenCastSession, this] {
        // A session can be closed before Start succeeds, in which case it has
        // never acquired a tray action.
        if (QAction *action = m_sessionActions.take(screenCastSession)) {
            m_menu.removeAction(action);
            action->deleteLater();
            qCInfo(SCREENCAST) << "xdpw: screen sharing indicator deactivated for"
                               << screenCastSession->handle();
        }

        if (m_sessionActions.isEmpty()) {
            m_tray->hide();
            m_tray->setToolTip(QString());
        } else {
            updateTrayToolTip();
        }

        const auto streams = screenCastSession->streams();
        for (const Stream &stream : streams) {
            globalIntergration->stopStreaming(stream.stream.data());
        }
    });

    return PortalResponse::Success;
}

void ScreencastPortalWayland::activateSessionIndicator(ScreenCastSession *session)
{
    if (!session || m_sessionActions.contains(session)) {
        return;
    }

    if (Session::getSession<ScreenCastSession>(session->handle()) != session) {
        return;
    }

    if (session->streams().isEmpty()) {
        qCWarning(SCREENCAST) << "xdpw: refusing to activate a sharing indicator without streams"
                              << session->handle();
        return;
    }

    const QString appName = session->appId();
    auto *action = new QAction(tr("Stop [%1] Sharing").arg(appName), &m_menu);
    action->setProperty(ApplicationNameProperty, appName);

    const QPointer<ScreenCastSession> guardedSession(session);
    connect(action, &QAction::triggered, this, [guardedSession] {
        if (guardedSession) {
            guardedSession->close();
        }
    });

    m_menu.addAction(action);
    m_sessionActions.insert(session, action);
    updateTrayToolTip();
    m_tray->show();

    qCInfo(SCREENCAST) << "xdpw: screen sharing indicator activated for"
                       << session->handle();

    const QPointer<QAction> guardedAction(action);
    // ApplicationManager may need activation itself. Resolve the friendly
    // name asynchronously so it cannot block portal or capture processing.
    AMHelpers::nameFromAMAsync(session->appId(),
                               action,
                               [this, guardedSession, guardedAction](QString resolvedName) {
        if (!guardedSession
            || !guardedAction
            || m_sessionActions.value(guardedSession.data()) != guardedAction.data()) {
            return;
        }

        if (resolvedName.isEmpty()) {
            resolvedName = guardedSession->appId();
        }
        guardedAction->setProperty(ApplicationNameProperty, resolvedName);
        guardedAction->setText(tr("Stop [%1] Sharing").arg(resolvedName));
        updateTrayToolTip();
    });
}

void ScreencastPortalWayland::updateTrayToolTip()
{
    const QList<QAction *> actions = m_menu.actions();
    if (actions.isEmpty()) {
        m_tray->setToolTip(QString());
        return;
    }

    const QString appName = actions.constLast()->property(ApplicationNameProperty).toString();
    m_tray->setToolTip(tr("Sharing Screen to [%1]").arg(appName));
}

uint ScreencastPortalWayland::SelectSources(const QDBusObjectPath &handle,
                                            const QDBusObjectPath &session_handle,
                                            const QString &app_id,
                                            const QVariantMap &options,
                                            QVariantMap &results)
{
    Q_UNUSED(results)

    qCDebug(SCREENCAST) << "SelectSource called with parameters:";
    qCDebug(SCREENCAST) << "    handle: " << handle.path();
    qCDebug(SCREENCAST) << "    session_handle: " << session_handle.path();
    qCDebug(SCREENCAST) << "    app_id: " << app_id;
    qCDebug(SCREENCAST) << "    options keys: " << options.keys();

    ScreenCastSession *session = Session::getSession<ScreenCastSession>(session_handle.path());

    if (!session) {
        qCWarning(SCREENCAST) << "Tried to select sources on non-existing session " << session_handle.path();
        return PortalResponse::OtherError;
    }

    session->setOptions(options);
    if (session->cursorMode() != PortalCommon::Hidden
        && session->cursorMode() != PortalCommon::Embedded) {
        qCWarning(SCREENCAST) << "xdpw: requested cursor mode is unavailable"
                              << session->cursorMode();
        session->close();
        return PortalResponse::OtherError;
    }

    if (session->type() == Session::RemoteDesktop) {
        RemoteDesktopSession *remoteDesktopSession = qobject_cast<RemoteDesktopSession *>(session);
        if (remoteDesktopSession) {
            remoteDesktopSession->setScreenSharingEnabled(true);
        }
    } else {
        const uint persistMode = options.value(QStringLiteral("persist_mode")).toUInt();
        if (persistMode > static_cast<uint>(PortalCommon::PersistUntilRevoked)) {
            qCWarning(SCREENCAST) << "xdpw: invalid persist mode" << persistMode;
            session->close();
            return PortalResponse::OtherError;
        }
        session->setPersistMode(PortalCommon::PersistMode(persistMode));

        // Convert the incoming QDBusArgument into an owned value now.  The
        // QDBusArgument is a view into the SelectSources message and must not
        // survive this call.
        const QVariant restoreOption =
                options.value(QStringLiteral("restore_data"));
        if (restoreOption.isValid()) {
            RestoreData ownedRestoreData;
            QString restoreError;
            if (readRestoreData(restoreOption, &ownedRestoreData, &restoreError)) {
                session->setRestoreData(QVariant::fromValue(ownedRestoreData));
            } else {
                qCWarning(SCREENCAST) << "xdpw: ignoring restore data:"
                                      << restoreError;
                session->setRestoreData(QVariant());
            }
        } else {
            session->setRestoreData(QVariant());
        }
    }

    // SelectSources only configures the session. In particular, do not query
    // PipeWire or compositor runtime state here: availability can change
    // between SelectSources and Start, and Start is the authoritative point
    // where the requested source types are intersected with what is currently
    // usable. Keeping this path free of external work also lets the frontend
    // advance its session state as soon as the configuration is accepted.
    return PortalResponse::Success;
}

class ScreencastPortalWayland::StartOperation : public QObject
{
public:
    StartOperation(ScreencastPortalWayland *portal,
                   const QDBusObjectPath &handle,
                   const QDBusMessage &message,
                   ScreenCastSession *session,
                   const QString &appId,
                   const QString &parentWindow,
                   PortalCommon::SourceTypes selectableTypes,
                   const QList<QPointer<QScreen>> &selectedOutputs,
                   const QRect &selectedRegion,
                   const QList<ToplevelInfoPtr> &selectedToplevels,
                   bool restoreSelection,
                   QObject *parent)
        : QObject(parent)
        , m_portal(portal)
        , m_session(session)
        , m_message(message)
        , m_appId(appId)
        , m_parentWindow(parentWindow)
        , m_selectableTypes(selectableTypes)
        , m_selectedOutputs(selectedOutputs)
        , m_selectedRegion(selectedRegion)
        , m_selectedToplevels(selectedToplevels)
        , m_restoreSelection(restoreSelection)
    {
        m_request = new Request2(handle, this, QStringLiteral("ScreenCast"));
        connect(m_request, &Request2::closeRequested, this, [this] {
            cancel();
        });
        if (m_session) {
            connect(m_session, &Session::closed, this, [this] {
                cancel();
            });
        }

        m_startTimeout.setSingleShot(true);
        connect(&m_startTimeout, &QTimer::timeout, this, [this] {
            fail(QStringLiteral("Timed out while starting the selected capture sources"));
        });
    }

    ~StartOperation() override
    {
        if (m_finished) {
            return;
        }
        globalIntergration->cancelStreaming(this);
        stopStartedStreams();
    }

    void start()
    {
        if (!m_request || !m_request->isRegistered()) {
            finish(PortalResponse::OtherError);
            return;
        }
        if (!sessionIsActive()) {
            finish(PortalResponse::OtherError);
            return;
        }

        if (m_restoreSelection) {
            m_allowRestore = true;
            beginStreams();
        } else {
            showChooser();
        }
    }

private:
    struct Source {
        enum class Kind {
            Output,
            Toplevel,
        };

        Kind kind = Kind::Output;
        QPointer<QScreen> output;
        ToplevelInfoPtr toplevel;
    };

    bool sessionIsActive() const
    {
        return m_session
                && !m_session->isClosed()
                && Session::getSession<ScreenCastSession>(m_session->handle())
                        == m_session.data();
    }

    void showChooser()
    {
        m_chooser = new ScreenCastChooser(m_appId,
                                          m_selectableTypes,
                                          m_session->multipleSources(),
                                          m_session->persistMode()
                                                  != PortalCommon::NoPersist,
                                          this);
        if (!m_chooser->windowHandle()) {
            qCWarning(SCREENCAST) << "xdpw: failed to create the source chooser";
            ScreenCastChooser *chooser = m_chooser.data();
            m_chooser.clear();
            chooser->deleteLater();
            finish(PortalResponse::OtherError);
            return;
        }

        m_chooser->showWindow();
        Utils::setParentWindow(m_chooser->windowHandle(), m_parentWindow);

        connect(m_chooser,
                &ScreenCastChooser::finished,
                this,
                [this](ScreenCastChooser::DialogResult result) {
            if (m_finished) {
                return;
            }
            if (result == ScreenCastChooser::DialogResult::Rejected) {
                finish(PortalResponse::Cancelled);
                return;
            }

            m_selectedOutputs = m_chooser->selectedOutputs();
            m_selectedRegion = m_chooser->selectedRegion();
            m_selectedToplevels = m_chooser->selectedToplevels();
            m_allowRestore = m_chooser->allowRestore();
            m_chooser->hideWindow();
            m_chooser.clear();

            const QPointer<StartOperation> self(this);
            QGuiApplication::sync();
            if (!self || m_finished) {
                return;
            }

            // The chooser is hidden before capture starts, but Treeland keeps
            // the closing surface for its animation.  Mirror the Access
            // dialog behaviour so the first recorded frame cannot contain the
            // portal chooser itself.
            QTimer::singleShot(WindowWithdrawalGracePeriodMs, this, [this] {
                if (!m_finished) {
                    beginStreams();
                }
            });
        });
    }

    bool allSourcesAreAvailable() const
    {
        return std::all_of(m_selectedOutputs.cbegin(),
                           m_selectedOutputs.cend(),
                           [](const QPointer<QScreen> &screen) {
            return screen && QGuiApplication::screens().contains(screen.data());
        })
                && std::all_of(m_selectedToplevels.cbegin(),
                               m_selectedToplevels.cend(),
                               [](const ToplevelInfoPtr &toplevel) {
            return globalIntergration->isToplevelAvailable(toplevel);
        });
    }

    void beginStreams()
    {
        if (m_finished) {
            return;
        }
        if (!sessionIsActive()) {
            finish(PortalResponse::OtherError);
            return;
        }

        const PortalCommon::SourceTypes selectedTypes =
                (m_selectedOutputs.isEmpty() ? PortalCommon::SourceTypes{}
                                             : PortalCommon::SourceTypes(PortalCommon::Monitor))
                | (m_selectedToplevels.isEmpty() ? PortalCommon::SourceTypes{}
                                                : PortalCommon::SourceTypes(PortalCommon::Window));
        const qsizetype sourceCount =
                m_selectedOutputs.size() + m_selectedToplevels.size();
        if (!selectedTypes
            || (selectedTypes & ~m_selectableTypes)
            || (!m_session->multipleSources() && sourceCount != 1)
            || sourceCount == 0) {
            qCWarning(SCREENCAST) << "xdpw: selection does not match SelectSources"
                                  << "requested" << m_selectableTypes.toInt()
                                  << "selected" << selectedTypes.toInt()
                                  << "multiple" << m_session->multipleSources();
            fail(QStringLiteral("The selected sources do not match the session"));
            return;
        }
        if (!allSourcesAreAvailable()) {
            fail(QStringLiteral("A selected source disappeared before capture started"));
            return;
        }

        m_sources.clear();
        for (const QPointer<QScreen> &output : std::as_const(m_selectedOutputs)) {
            Source source;
            source.kind = Source::Kind::Output;
            source.output = output;
            m_sources.append(source);
        }
        for (const ToplevelInfoPtr &toplevel : std::as_const(m_selectedToplevels)) {
            Source source;
            source.kind = Source::Kind::Toplevel;
            source.toplevel = toplevel;
            m_sources.append(source);
        }

        m_pendingCount = m_sources.size();
        m_startTimeout.start(StartTimeoutMs);

        for (const Source &source : std::as_const(m_sources)) {
            if (source.kind == Source::Kind::Output) {
                globalIntergration->startStreamingOutput(
                        source.output.data(),
                        m_session->cursorMode(),
                        this,
                        [this](Stream stream) {
                    onStreamResult(std::move(stream));
                });
            } else {
                globalIntergration->startStreamingToplevel(
                        source.toplevel,
                        m_session->cursorMode(),
                        this,
                        [this](Stream stream) {
                    onStreamResult(std::move(stream));
                });
            }
        }
    }

    void onStreamResult(Stream stream)
    {
        if (m_finished) {
            if (stream.stream) {
                globalIntergration->stopStreaming(stream.stream.data());
            }
            return;
        }
        if (!stream.isValid()) {
            fail(QStringLiteral("Failed to start a selected PipeWire stream"));
            return;
        }

        m_streams.append(stream);
        if (--m_pendingCount == 0) {
            // Do not send the reply or delete this operation from inside a
            // PipeWire ready callback.  Let the event loop drain first.
            QMetaObject::invokeMethod(this, [this] {
                complete();
            }, Qt::QueuedConnection);
        }
    }

    void complete()
    {
        if (m_finished) {
            return;
        }
        m_startTimeout.stop();

        if (!sessionIsActive()) {
            fail(QStringLiteral("The session closed before capture started"));
            return;
        }
        if (m_streams.isEmpty() || !allSourcesAreAvailable()) {
            fail(QStringLiteral("A selected source disappeared while its stream was starting"));
            return;
        }
        for (const Stream &stream : std::as_const(m_streams)) {
            if (!stream.isValid()
                || !globalIntergration->isStreamActive(stream.stream.data())) {
                fail(QStringLiteral("A selected PipeWire stream is no longer active"));
                return;
            }
        }

        if (!m_session->setStreams(m_streams)) {
            fail(QStringLiteral("Could not attach the streams to the session"));
            return;
        }

        QVariantMap results;
        results.insert(QStringLiteral("streams"), QVariant::fromValue<Streams>(m_streams));
        const PortalCommon::PersistMode effectivePersistMode =
                m_allowRestore ? m_session->persistMode() : PortalCommon::NoPersist;
        m_session->setPersistMode(effectivePersistMode);
        results.insert(QStringLiteral("persist_mode"), quint32(effectivePersistMode));
        if (effectivePersistMode != PortalCommon::NoPersist) {
            QVariantList outputNames;
            for (const QPointer<QScreen> &screen : std::as_const(m_selectedOutputs)) {
                if (screen) {
                    outputNames << screen->name();
                }
            }

            QVariantList toplevelIdentifiers;
            for (const ToplevelInfoPtr &toplevel : std::as_const(m_selectedToplevels)) {
                if (toplevel) {
                    toplevelIdentifiers << toplevel->identifier;
                }
            }

            QVariantMap restoreMap;
            restoreMap.insert(QStringLiteral("outputs"), outputNames);
            restoreMap.insert(QStringLiteral("region"), m_selectedRegion);
            restoreMap.insert(QStringLiteral("toplevels"), QVariant::fromValue(toplevelIdentifiers));

            const RestoreData restoreData(QStringLiteral("DDE"),
                                          RestoreData::currentRestoreDataVersion(),
                                          restoreMap);
            results.insert(QStringLiteral("restore_data"), QVariant::fromValue(restoreData));
        }

        if (m_portal) {
            m_portal->activateSessionIndicator(m_session.data());
        }
        finish(PortalResponse::Success, results);
    }

    void cancel()
    {
        if (m_finished) {
            return;
        }
        if (m_chooser) {
            m_chooser->reject();
            return;
        }

        globalIntergration->cancelStreaming(this);
        stopStartedStreams();
        finish(PortalResponse::Cancelled);
    }

    void fail(const QString &reason)
    {
        if (m_finished) {
            return;
        }
        qCWarning(SCREENCAST) << "xdpw:" << reason;
        globalIntergration->cancelStreaming(this);
        stopStartedStreams();
        finish(PortalResponse::OtherError);
    }

    void stopStartedStreams()
    {
        for (const Stream &stream : std::as_const(m_streams)) {
            if (stream.stream) {
                globalIntergration->stopStreaming(stream.stream.data());
            }
        }
        m_streams.clear();
    }

    void finish(PortalResponse::Response response, const QVariantMap &results = {})
    {
        if (m_finished) {
            return;
        }
        m_finished = true;
        m_startTimeout.stop();

        if (response != PortalResponse::Success) {
            globalIntergration->cancelStreaming(this);
            stopStartedStreams();
        }
        if (m_chooser) {
            m_chooser->hideWindow();
            m_chooser.clear();
        }
        if (m_request) {
            m_request->unregister();
        }

        const QDBusMessage reply = m_message.createReply(
                QVariantList{QVariant::fromValue(uint(response)), results});
        if (!QDBusConnection::sessionBus().send(reply)) {
            qCWarning(SCREENCAST) << "Failed to send the ScreenCast response";
        }
        deleteLater();
    }

    QPointer<ScreencastPortalWayland> m_portal;
    QPointer<ScreenCastSession> m_session;
    QPointer<Request2> m_request;
    QPointer<ScreenCastChooser> m_chooser;
    QDBusMessage m_message;
    QString m_appId;
    QString m_parentWindow;
    PortalCommon::SourceTypes m_selectableTypes;
    QList<QPointer<QScreen>> m_selectedOutputs;
    QRect m_selectedRegion;
    QList<ToplevelInfoPtr> m_selectedToplevels;
    QList<Source> m_sources;
    Streams m_streams;
    bool m_restoreSelection = false;
    bool m_allowRestore = false;
    bool m_finished = false;
    qsizetype m_pendingCount = 0;
    QTimer m_startTimeout;
};

void ScreencastPortalWayland::Start(const QDBusObjectPath &handle,
                                    const QDBusObjectPath &session_handle,
                                    const QString &app_id,
                                    const QString &parent_window,
                                    const QVariantMap &options,
                                    const QDBusMessage &message,
                                    uint &replyResponse,
                                    QVariantMap &replyResults)
{
    qCDebug(SCREENCAST) << "Start called with parameters:";
    qCDebug(SCREENCAST) << "    handle: " << handle.path();
    qCDebug(SCREENCAST) << "    session_handle: " << session_handle.path();
    qCDebug(SCREENCAST) << "    app_id: " << app_id;
    qCDebug(SCREENCAST) << "    parent_window: " << parent_window;
    qCDebug(SCREENCAST) << "    options keys: " << options.keys();

    Q_UNUSED(replyResponse)
    Q_UNUSED(replyResults)

    QPointer<ScreenCastSession> session =
            Session::getSession<ScreenCastSession>(session_handle.path());
    if (!session) {
        qCWarning(SCREENCAST) << "Tried to call start on non-existing session"
                              << session_handle.path();
        replyResponse = PortalResponse::OtherError;
        return;
    }

    if (QGuiApplication::screens().isEmpty()) {
        qCWarning(SCREENCAST) << "Failed to show dialog as there is no screen to select";
        replyResponse = PortalResponse::OtherError;
        return;
    }

    const PortalCommon::SourceTypes availableTypes =
            PortalCommon::SourceTypes::fromInt(AvailableSourceTypes());
    const PortalCommon::SourceTypes selectableTypes = session->types() & availableTypes;
    if (!selectableTypes) {
        qCWarning(SCREENCAST) << "xdpw: no requested source type is currently available";
        replyResponse = PortalResponse::OtherError;
        return;
    }

    bool restoreSelection = false;
    QList<QPointer<QScreen>> selectedOutputs;
    QList<ToplevelInfoPtr> selectedToplevels;
    QRect selectedRegion;
    const QVariant restoreDataOption = session->restoreData();
    // Match xdg-desktop-portal-kde: restore data is only a shortcut for a
    // session the caller explicitly asked to persist. A restore_data value
    // arriving without persist_mode must not bypass the consent dialog.
    const bool restoreRequested = session->persistMode() != PortalCommon::NoPersist
            && session->restoreRequested();
    if (restoreRequested) {
        RestoreData restoreData;
        QString restoreError;
        if (!readRestoreData(restoreDataOption, &restoreData, &restoreError)) {
            qCWarning(SCREENCAST) << "xdpw: ignoring restore data:" << restoreError;
        } else if (restoreData.session == QLatin1String("DDE")
                   && restoreData.version == RestoreData::currentRestoreDataVersion()) {
            const QVariantMap restoreDataPayload = restoreData.payload;
            const QVariantList restoreOutputs =
                    restoreDataPayload[QStringLiteral("outputs")].toList();
            const QVariantList restoreToplevels =
                    restoreDataPayload[QStringLiteral("toplevels")].toList();
            bool restoreAttempted = false;
            bool restoreValid = true;
            if (!restoreOutputs.isEmpty()) {
                restoreAttempted = true;
                if (!selectableTypes.testFlag(PortalCommon::Monitor)) {
                    restoreValid = false;
                } else {
                    ScreenListModel model(this);
                    for (const auto &outputUniqueId : restoreOutputs) {
                        for (int i = 0, c = model.rowCount(); i < c; ++i) {
                            QScreen *iOutput = model.outputAt(i);
                            if (iOutput && iOutput->name() == outputUniqueId) {
                                selectedOutputs << iOutput;
                                break;
                            }
                        }
                    }
                    restoreValid = restoreValid
                            && selectedOutputs.count() == restoreOutputs.count();
                }
            }

            const QRect restoreRegion =
                    restoreDataPayload[QStringLiteral("region")].value<QRect>();
            if (restoreRegion.isValid()) {
                // Region capture is not implemented by this backend. Never
                // silently turn restored region data into a monitor stream.
                restoreAttempted = true;
                restoreValid = false;
            }

            if (!restoreToplevels.isEmpty()) {
                restoreAttempted = true;
                if (!selectableTypes.testFlag(PortalCommon::Window)) {
                    restoreValid = false;
                } else {
                    const QList<ToplevelInfoPtr> availableToplevels =
                            globalIntergration->m_context->toplevels();
                    for (const auto &toplevelIdentifier : restoreToplevels) {
                        for (const ToplevelInfoPtr &info : availableToplevels) {
                            if (info && toplevelIdentifier == info->identifier) {
                                selectedToplevels << info;
                                break;
                            }
                        }
                    }
                    restoreValid = restoreValid
                            && selectedToplevels.count() == restoreToplevels.count();
                }
            }

            const qsizetype restoredSourceCount =
                    selectedOutputs.size() + selectedToplevels.size();
            restoreSelection = restoreAttempted
                    && restoreValid
                    && restoredSourceCount > 0
                    && (session->multipleSources() || restoredSourceCount == 1);
        }
    }

    if (restoreSelection) {
        qCInfo(SCREENCAST) << "xdpw: restoring source selection"
                           << "outputs" << selectedOutputs.size()
                           << "toplevels" << selectedToplevels.size();
    } else if (restoreRequested) {
        qCInfo(SCREENCAST) << "xdpw: restore data is unavailable; showing source chooser";
    }

    if (!restoreSelection) {
        selectedOutputs.clear();
        selectedToplevels.clear();
        selectedRegion = {};
    }

    message.setDelayedReply(true);
    auto *operation = new StartOperation(this,
                                         handle,
                                         message,
                                         session,
                                         app_id,
                                         parent_window,
                                         selectableTypes,
                                         selectedOutputs,
                                         selectedRegion,
                                         selectedToplevels,
                                         restoreSelection,
                                         this);
    operation->start();
}
