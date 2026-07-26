// SPDX-FileCopyrightText: 2025-2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#pragma once

#include "portalcommon.h"
#include "abstractpipewirestream.h"
#include "toplevelmodel.h"

#include <QDBusArgument>
#include <QObject>
#include <QPointer>
#include <QScreen>

#include <functional>
#include <memory>

struct Stream {
    QPointer<AbstractPipeWireStream> stream;
    uint nodeId = SPA_ID_INVALID;
    QPointer<QScreen> output;
    QVariantMap map;
    bool isValid() const { return !stream.isNull() && nodeId != SPA_ID_INVALID; }
    void close() const
    {
        if (stream) {
            stream->deleteLater();
        }
    }
};

typedef QList<Stream> Streams;

QDebug operator<<(QDebug dbg, const Stream &c);

const QDBusArgument &operator<<(QDBusArgument &arg, const Stream &stream);
const QDBusArgument &operator>>(const QDBusArgument &arg, Stream &stream);

class ScreencastPortalWayland;

class TreelandIntergration : public QObject
{
    Q_OBJECT
public:
    explicit TreelandIntergration(QObject *parent = nullptr);
    ~TreelandIntergration() override;

    void init();
    bool isStreamingEnbled() const;
    bool isStreamingAvailable() const;
    bool isOutputStreamingAvailable() const;
    bool isToplevelStreamingAvailable() const;
    bool isStreamActive(AbstractPipeWireStream *stream) const;
    bool isToplevelAvailable(const ToplevelInfoPtr &toplevel) const;

    using StreamCallback = std::function<void(Stream)>;

    void startStreamingOutput(QScreen *screen,
                              PortalCommon::CursorModes mode,
                              QObject *context,
                              StreamCallback callback);
    // Compatibility synchronous entry point used by the upstream RemoteDesktop portal.
    Stream startStreamingOutput(QScreen *screen, PortalCommon::CursorModes mode);
    // Stream startStreamingRegion(const QRect &region, PortalCommon::CursorModes mode);
    void startStreamingToplevel(const ToplevelInfoPtr &toplevel,
                                PortalCommon::CursorModes mode,
                                QObject *context,
                                StreamCallback callback);

    void startStreaming(AbstractPipeWireStream *stream,
                        const QVariantMap &streamOptions,
                        QObject *context,
                        StreamCallback callback);
    void cancelStreaming(QObject *owner);
    void stopStreaming(AbstractPipeWireStream *stream);
    void stopStreaming(uint nodeId);

private:
    struct PendingStream {
        QPointer<AbstractPipeWireStream> stream;
        QPointer<QObject> owner;
        std::shared_ptr<bool> canceled;
    };

    friend class ScreencastPortalWayland;
    QList<Stream> m_streams;
    QList<PendingStream> m_pendingStreams;
    QPointer<ScreenCastContext> m_context;
};

Q_DECLARE_METATYPE(Stream)
Q_DECLARE_METATYPE(Streams)
