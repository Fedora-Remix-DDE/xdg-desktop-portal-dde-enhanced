// SPDX-FileCopyrightText: 2021 - 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#pragma once

#include <QDBusAbstractAdaptor>
#include <QDBusObjectPath>
#include <QColor>
#include <QMap>
#include <QVariantMap>
#include <qdbusextratypes.h>
#include <qobjectdefs.h>
#include <QEvent>

class QDBusMessage;

class SettingsPortal : public QDBusAbstractAdaptor
{
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.freedesktop.impl.portal.Settings")
    Q_PROPERTY(uint version READ version CONSTANT)
    inline uint version() const { return 1; }

public:
    // Values of org.freedesktop.appearance color-scheme
    enum ColorScheme : uint {
        NoPreference = 0,
        PreferDark = 1,
        PreferLight = 2,
    };

    explicit SettingsPortal(QObject *parent);
    ~SettingsPortal() = default;
    bool eventFilter(QObject *obj, QEvent *event) override;

    // Values reported by the compositor, used instead of the Qt palette once set.
    void setColorScheme(uint scheme);
    void setAccentColor(const QColor &color);
    void resetAppearance();

public slots:
    QMap<QString, QVariantMap> ReadAll(const QStringList &groups, const QDBusMessage &message);
    QDBusVariant Read(const QString &group, const QString &key, const QDBusMessage &message);

signals:
    void SettingChanged(const QString &group, const QString &key, const QDBusVariant &value);
private slots:
    void onAppearanceChanged(const QString &property, const QString &value);
    void onGtkSettingChanged(const QString &group, const QString &key, const QDBusVariant &value);
private:
    void refreshFromAppearanceService();
    void onPaletteChanged();
    void updateColorScheme(uint scheme);
    void updateAccentColor(const QColor &color);
    QMap<QString, QVariantMap> nativeSettings(const QStringList &groups) const;
    void updateAccentFromActiveColors(uint scheme);
    QColor paletteAccentColor() const;
    QColor currentAccentColor() const;
    QDBusVariant readFdoColorScheme() const;
    QDBusVariant readAccentColor() const;

    // Remember the last reported values even while the palette is in use.
    bool m_hasColorScheme = false;
    uint m_colorScheme = NoPreference;
    enum class AccentSource { Palette, Native, ActiveColors };
    AccentSource m_accentSource = AccentSource::Palette;
    QColor m_accentColor;
    QStringList m_activeColors;
    quint64 m_appearanceGeneration = 0;
};
