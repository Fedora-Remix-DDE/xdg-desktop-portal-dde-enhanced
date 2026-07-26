// SPDX-FileCopyrightText: 2025-2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#pragma once

#include <QObject>
#include <QtQmlIntegration>

#include <algorithm>
#include <cmath>
#include <cstdint>

// QScreen::refreshRate() can be zero or NaN for virtual/headless outputs.
// A zero max_framerate makes PipeWire negotiate a 1 fps stream, so fall back
// to a sane desktop default and clamp absurd values.
inline uint32_t saneScreencastFramerate(qreal refreshRate)
{
    constexpr uint32_t fallbackFramerate = 60;
    constexpr uint32_t maximumFramerate = 240;
    if (!std::isfinite(refreshRate) || refreshRate < 1.0) {
        return fallbackFramerate;
    }
    return std::clamp<uint32_t>(
            static_cast<uint32_t>(std::lround(refreshRate)),
            1U,
            maximumFramerate);
}

class PortalCommon : public QObject
{
    Q_OBJECT
    QML_ELEMENT
public:
    enum SourceType {
        Any = 0,
        Monitor = 1,
        Window = 2,
    };
    Q_ENUM(SourceType)
    Q_DECLARE_FLAGS(SourceTypes, SourceType)

    enum CursorModes {
        Hidden = 1,
        Embedded = 2,
        Metadata = 4,
    };
    Q_ENUM(CursorModes)

    enum PersistMode {
        NoPersist = 0,
        PersistWhileRunning = 1,
        PersistUntilRevoked = 2,
    };
    Q_ENUM(PersistMode)

    enum BufferType {
        SHM = 0,
        DMABUF = 1,
    };
    Q_ENUM(BufferType)

    enum DeviceType {
        None = 0x0,
        Keyboard = 0x1,
        Pointer = 0x2,
        TouchScreen = 0x4,
        All = (Keyboard | Pointer | TouchScreen),
    };
    Q_DECLARE_FLAGS(DeviceTypes, DeviceType)
};

Q_DECLARE_OPERATORS_FOR_FLAGS(PortalCommon::DeviceTypes)
