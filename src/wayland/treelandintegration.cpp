// SPDX-FileCopyrightText: 2025-2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#include "treelandintegration.h"
#include "loggings.h"
#include "outputpipewirestream.h"
#include "toplevelpipewirestream.h"

#include <QEventLoop>
#include <QRect>
#include <QTimer>

#include <QDBusMetaType>

#include <algorithm>

QDebug operator<<(QDebug dbg, const Stream &c)
{
    dbg.nospace() << "Stream(" << c.map << ", " << c.nodeId << ")";
    return dbg.space();
}

const QDBusArgument &operator>>(const QDBusArgument &arg, Stream &stream)
{
    arg.beginStructure();
    arg >> stream.nodeId;

    arg.beginMap();
    while (!arg.atEnd()) {
        QString key;
        QVariant map;
        arg.beginMapEntry();
        arg >> key >> map;
        arg.endMapEntry();
        stream.map.insert(key, map);
    }
    arg.endMap();
    arg.endStructure();

    return arg;
}

const QDBusArgument &operator<<(QDBusArgument &arg, const Stream &stream)
{
    arg.beginStructure();
    arg << stream.nodeId;
    arg << stream.map;
    arg.endStructure();

    return arg;
}

TreelandIntergration::TreelandIntergration(QObject *parent)
    : QObject(parent)
    , m_context(new ScreenCastContext(this))
{
    qDBusRegisterMetaType<Stream>();
    qDBusRegisterMetaType<Streams>();
}

TreelandIntergration::~TreelandIntergration()
{
    const QList<Stream> streams = m_streams;
    m_streams.clear();
    for (const Stream &stream : streams) {
        if (stream.stream) {
            delete stream.stream.data();
        }
    }
}

void TreelandIntergration::init()
{

}

bool TreelandIntergration::isStreamingEnbled() const
{
    return !m_streams.isEmpty();
}

bool TreelandIntergration::isStreamingAvailable() const
{
    return isOutputStreamingAvailable() || isToplevelStreamingAvailable();
}

bool TreelandIntergration::isOutputStreamingAvailable() const
{
    const bool available = m_context
            && m_context->pipeWireAvailable()
            && m_context->imageCopyCaptureManagerActive()
            && m_context->outputImageCaptureSourceManagerActive()
            && (m_context->linuxDmaBufInterfaceActive() || m_context->shmInterfaceActive());
    if (!available && m_context) {
        qCWarning(SCREENCAST) << "Output capture capabilities:"
                               << "linuxDmaBuf=" << m_context->linuxDmaBufInterfaceActive()
                               << "shm=" << m_context->shmInterfaceActive()
                               << "outputImageCaptureSource=" << m_context->outputImageCaptureSourceManagerActive()
                               << "imageCopyCapture=" << m_context->imageCopyCaptureManagerActive();
    }
    return available;
}

bool TreelandIntergration::isToplevelStreamingAvailable() const
{
    const bool available = m_context
            && m_context->pipeWireAvailable()
            && m_context->imageCopyCaptureManagerActive()
            && m_context->foreignToplevelListActive()
            && m_context->foreignToplevelImageCaptureSourceManagerActive()
            && (m_context->linuxDmaBufInterfaceActive() || m_context->shmInterfaceActive());
    if (!available && m_context) {
        qCWarning(SCREENCAST) << "Toplevel capture capabilities:"
                               << "linuxDmaBuf=" << m_context->linuxDmaBufInterfaceActive()
                               << "shm=" << m_context->shmInterfaceActive()
                               << "foreignToplevelImageCaptureSource=" << m_context->foreignToplevelImageCaptureSourceManagerActive()
                               << "imageCopyCapture=" << m_context->imageCopyCaptureManagerActive();
    }
    return available;
}

bool TreelandIntergration::isStreamActive(AbstractPipeWireStream *stream) const
{
    return stream
            && std::any_of(m_streams.cbegin(),
                           m_streams.cend(),
                           [stream](const Stream &candidate) {
        return candidate.stream.data() == stream;
    });
}

bool TreelandIntergration::isToplevelAvailable(const ToplevelInfoPtr &toplevel) const
{
    return m_context
            && toplevel
            && toplevel->handle
            && toplevel->handle->isInitialized()
            && m_context->containsToplevel(toplevel->identifier);
}

void TreelandIntergration::startStreamingOutput(QScreen *screen,
                                                PortalCommon::CursorModes mode,
                                                QObject *context,
                                                StreamCallback callback)
{
    if (!screen || !isOutputStreamingAvailable()) {
        if (callback) {
            const QPointer<QObject> guardedContext(context);
            if (!guardedContext) {
                return;
            }
            QMetaObject::invokeMethod(guardedContext.data(),
                                      [callback = std::move(callback)]() mutable {
                callback({});
            },
                                      Qt::QueuedConnection);
        }
        return;
    }

    qCInfo(SCREENCAST) << "xdpw: start streaming output" << screen->name();
    auto *stream = new OutputPipeWireStream(m_context, mode, screen, this);
    // The portal stream metadata uses compositor logical coordinates, as
    // required by the ScreenCast interface.  It is intentionally not
    // multiplied by devicePixelRatio: the PipeWire video size is negotiated in
    // physical pixels separately, and the two may differ for integer or
    // fractional output scaling.
    const QRect geometry = screen->geometry();
    const QPointer<QScreen> guardedScreen(screen);

    // Keep the upstream Stream::output reference used by RemoteDesktop
    // absolute pointer mapping.
    auto wrappedCallback = [callback = std::move(callback), guardedScreen](Stream stream) mutable {
        stream.output = guardedScreen;
        if (callback) {
            callback(std::move(stream));
        }
    };

    // xdg-desktop-portal-kde/KWin expose one PipeWire stream per selected
    // output. Keep that shape here so every monitor keeps its own position,
    // size and lifetime instead of merging the workspace into one stream.
    startStreaming(stream,
                   {
                           {QLatin1String("position"), geometry.topLeft()},
                           {QLatin1String("size"), geometry.size()},
                           {QLatin1String("source_type"), static_cast<uint>(PortalCommon::Monitor)}
                   },
                   context,
                   std::move(wrappedCallback));
}

Stream TreelandIntergration::startStreamingOutput(QScreen *screen,
                                                  PortalCommon::CursorModes mode)
{
    Stream result;
    bool finished = false;
    QEventLoop loop;
    QTimer guard;
    guard.setSingleShot(true);
    QObject::connect(&guard, &QTimer::timeout, &loop, &QEventLoop::quit);
    startStreamingOutput(screen,
                         mode,
                         &loop,
                         [&result, &finished, &loop](Stream stream) {
        result = stream;
        finished = true;
        loop.quit();
    });
    if (!finished) {
        // Local startStreaming has an internal 3 s watchdog; give it margin
        // so its queued failure callback always reaches this loop.
        guard.start(4000);
        loop.exec();
    }
    return result;
}

// Stream TreelandIntergration::startStreamingRegion(const QRect &region, PortalCommon::CursorModes mode)
// {
//     auto stream = new PipeWireStream(m_context, region, mode, this);
//     if (stream) {
//         qCWarning(SCREENCAST) << "Cannot stream for region" << region;
//         return Stream{};
//     }
//     return startStreaming(stream,
//                           {
//                                   {QLatin1String("size"), region.size()},
//                                   {QLatin1String("source_type"), static_cast<uint>(PortalCommon::Monitor)}
//                           });
// }

void TreelandIntergration::startStreamingToplevel(const ToplevelInfoPtr &toplevel,
                                                  PortalCommon::CursorModes mode,
                                                  QObject *context,
                                                  StreamCallback callback)
{
    if (!toplevel || !isToplevelStreamingAvailable()) {
        if (callback) {
            const QPointer<QObject> guardedContext(context);
            if (!guardedContext) {
                return;
            }
            QMetaObject::invokeMethod(guardedContext.data(),
                                      [callback = std::move(callback)]() mutable {
                callback({});
            },
                                      Qt::QueuedConnection);
        }
        return;
    }

    qCDebug(SCREENCAST) << "start streaming toplevel:" << toplevel->appID;
    auto *stream = new ToplevelPipeWireStream(m_context, mode, toplevel, this);

    startStreaming(stream,
                   {
                           {QLatin1String("source_type"), static_cast<uint>(PortalCommon::Window)}
                   },
                   context,
                   std::move(callback));
}

void TreelandIntergration::startStreaming(AbstractPipeWireStream *stream,
                                          const QVariantMap &streamOptions,
                                          QObject *context,
                                          StreamCallback callback)
{
    if (!stream) {
        if (callback) {
            callback({});
        }
        return;
    }

    qCInfo(SCREENCAST) << "xdpw: starting stream" << stream;

    auto canceled = std::make_shared<bool>(false);
    m_pendingStreams.append({stream, context, canceled});

    auto *timeout = new QTimer(stream);
    timeout->setSingleShot(true);

    const auto removePending = [this, stream] {
        const auto it = std::find_if(m_pendingStreams.begin(),
                                     m_pendingStreams.end(),
                                     [stream](const PendingStream &pending) {
            return pending.stream.data() == stream;
        });
        if (it != m_pendingStreams.end()) {
            m_pendingStreams.erase(it);
        }
    };

    // A failure may be emitted synchronously from startScreencast(), which is
    // called from the caller's start() path. Queue it so the caller cannot be
    // deleted while it is still iterating its source list.
    const QPointer<QObject> guardedContext(context);
    auto deliverFailure = [guardedContext, callback, canceled](const QString &error) mutable {
        if (*canceled) {
            return;
        }
        *canceled = true;
        qCWarning(SCREENCAST) << "xdpw: failed to start stream" << error;
        if (!callback || !guardedContext) {
            return;
        }
        QMetaObject::invokeMethod(guardedContext.data(),
                                  [callback = std::move(callback)]() mutable {
            callback({});
        },
                                  Qt::QueuedConnection);
    };

    auto succeed = [this, stream, streamOptions, callback, canceled, timeout, guardedContext](
                                 uint32_t nodeId) mutable {
        if (*canceled || !guardedContext) {
            *canceled = true;
            stream->deleteLater();
            return;
        }
        *canceled = true;
        timeout->stop();

        Stream ret;
        ret.stream = stream;
        ret.nodeId = nodeId;
        ret.map = streamOptions;
        m_streams.append(ret);

        const QPointer<AbstractPipeWireStream> activeStream(stream);
        connect(stream, &AbstractPipeWireStream::closed, this, [this, activeStream](uint32_t) {
            if (activeStream) {
                stopStreaming(activeStream.data());
            }
        });
        connect(stream, &AbstractPipeWireStream::failed, this,
                [nodeId](const QString &error) {
            qCWarning(SCREENCAST) << "xdpw: active stream failed" << nodeId << error;
        });
        connect(stream, &QObject::destroyed, this, [this, nodeId] {
            const auto iterator = std::find_if(m_streams.begin(),
                                               m_streams.end(),
                                               [nodeId](const Stream &candidate) {
                return candidate.nodeId == nodeId
                        && candidate.stream.isNull();
            });
            if (iterator != m_streams.end()) {
                m_streams.erase(iterator);
            }
        });

        qCInfo(SCREENCAST) << "xdpw: stream ready" << ret.nodeId;
        if (callback) {
            callback(ret);
        }
    };

    connect(stream, &AbstractPipeWireStream::ready, stream,
            [this, stream, succeed, removePending, canceled](uint32_t nodeId) mutable {
        removePending();
        if (*canceled) {
            stream->deleteLater();
            return;
        }
        succeed(nodeId);
    });
    connect(stream, &AbstractPipeWireStream::failed, stream,
            [stream, deliverFailure, removePending](const QString &error) mutable {
        removePending();
        deliverFailure(error);
        stream->deleteLater();
    });
    connect(stream, &AbstractPipeWireStream::closed, stream,
            [stream, deliverFailure, removePending](uint32_t) mutable {
        removePending();
        deliverFailure(QStringLiteral("Capture stream closed before the PipeWire node was ready"));
        stream->deleteLater();
    });
    connect(timeout, &QTimer::timeout, stream,
            [stream, deliverFailure, removePending]() mutable {
        removePending();
        deliverFailure(QStringLiteral("Timed out while waiting for the PipeWire node"));
        stream->deleteLater();
    });

    if (stream->startScreencast() != 0) {
        removePending();
        deliverFailure(QStringLiteral("Failed to create the image-copy capture source"));
        stream->deleteLater();
        return;
    }
    if (*canceled) {
        return;
    }
    if (stream->nodeId() != SPA_ID_INVALID) {
        removePending();
        succeed(stream->nodeId());
        return;
    }
    timeout->start(3000);
}

void TreelandIntergration::cancelStreaming(QObject *owner)
{
    if (!owner) {
        return;
    }

    const auto pending = m_pendingStreams;
    for (const PendingStream &entry : pending) {
        if (entry.owner.data() != owner) {
            continue;
        }
        if (entry.canceled) {
            *entry.canceled = true;
        }
        if (entry.stream) {
            entry.stream->deleteLater();
        }
    }

    m_pendingStreams.erase(
            std::remove_if(m_pendingStreams.begin(),
                           m_pendingStreams.end(),
                           [owner](const PendingStream &entry) {
        return entry.owner.data() == owner;
    }),
            m_pendingStreams.end());
}

void TreelandIntergration::stopStreaming(uint nodeId)
{
    const auto iterator = std::find_if(m_streams.begin(),
                                       m_streams.end(),
                                       [nodeId](const Stream &candidate) {
        return candidate.nodeId == nodeId;
    });
    if (iterator == m_streams.end()) {
        return;
    }

    const Stream stream = *iterator;
    m_streams.erase(iterator);
    stream.close();
}

void TreelandIntergration::stopStreaming(AbstractPipeWireStream *streamObject)
{
    if (!streamObject) {
        return;
    }

    const auto iterator = std::find_if(m_streams.begin(),
                                       m_streams.end(),
                                       [streamObject](const Stream &candidate) {
        return candidate.stream.data() == streamObject;
    });
    if (iterator == m_streams.end()) {
        return;
    }

    const Stream stream = *iterator;
    m_streams.erase(iterator);
    stream.close();
}
