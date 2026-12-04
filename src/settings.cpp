// SPDX-FileCopyrightText: 2021 - 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#include "settings.h"

#include "dbushelpers.h"

#include <QApplication>
#include <QDBusConnection>
#include <QDBusError>
#include <QDBusMessage>
#include <QDBusMetaType>
#include <QDBusPendingCallWatcher>
#include <QDBusPendingReply>
#include <QDBusServiceWatcher>
#include <QLoggingCategory>
#include <QPalette>
#include <QEvent>
#include <QGSettings/QGSettings>
#include <QList>
#include <QPair>

Q_LOGGING_CATEGORY(XdgDesktopDDESetting, "xdg-dde-settings")

static constexpr auto AppearanceService = "org.deepin.dde.Appearance1";
static constexpr auto AppearancePath = "/org/deepin/dde/Appearance1";
static constexpr auto AppearanceInterface = "org.deepin.dde.Appearance1";
static constexpr auto InterfaceGroup = "org.gnome.desktop.interface";
static constexpr auto WmPreferencesGroup = "org.gnome.desktop.wm.preferences";

// Portals expose GSettings by their dash-separated D-Bus key names while
// QGSettings uses camelCase. Forward the GTK interface keys so sandboxed and
// native GTK applications see the same settings. GTK 4 on Wayland resolves
// gtk-im-module through the settings portal and falls back to "simple" (no
// input method) when this key is missing, so it must be included here.
using PassthroughKey = QPair<QString, QString>;
static const QList<PassthroughKey> InterfaceKeys = {
    { QStringLiteral("gtk-theme"), QStringLiteral("gtkTheme") },
    { QStringLiteral("icon-theme"), QStringLiteral("iconTheme") },
    { QStringLiteral("font-name"), QStringLiteral("fontName") },
    { QStringLiteral("monospace-font-name"), QStringLiteral("monospaceFontName") },
    { QStringLiteral("cursor-theme"), QStringLiteral("cursorTheme") },
    { QStringLiteral("cursor-size"), QStringLiteral("cursorSize") },
    { QStringLiteral("color-scheme"), QStringLiteral("colorScheme") },
    { QStringLiteral("document-font-name"), QStringLiteral("documentFontName") },
    { QStringLiteral("text-scaling-factor"), QStringLiteral("textScalingFactor") },
    { QStringLiteral("enable-animations"), QStringLiteral("enableAnimations") },
    { QStringLiteral("gtk-im-module"), QStringLiteral("gtkImModule") },
};
static const QList<PassthroughKey> WmPreferencesKeys = {
    { QStringLiteral("button-layout"), QStringLiteral("buttonLayout") },
};

template<typename T, typename Handler>
static void querySetting(QObject *context, const QDBusMessage &request, Handler handleReply)
{
    // Appearance service queries must not block the event loop that drives
    // capture, dialogs and Request.Close.
    auto *watcher = new QDBusPendingCallWatcher(
            QDBusConnection::sessionBus().asyncCall(request, 1000), context);
    QObject::connect(watcher, &QDBusPendingCallWatcher::finished, context,
                     [handleReply](QDBusPendingCallWatcher *call) {
                         call->deleteLater();
                         handleReply(QDBusPendingReply<T>(*call));
                     });
}

static uint colorSchemeFromTheme(const QString &theme)
{
    if (theme.endsWith(QLatin1String("dark")))
        return SettingsPortal::PreferDark;
    if (theme.endsWith(QLatin1String("light")))
        return SettingsPortal::PreferLight;
    return SettingsPortal::NoPreference;
}

static bool groupMatches(const QString &group, const QStringList &patterns)
{
    // ReadAll([]) and ReadAll([""]) both request every namespace.
    if (patterns.isEmpty())
        return true;

    for (const QString &pattern : patterns) {
        if (pattern.isEmpty()) {
            return true;
        }

        if (pattern == group) {
            return true;
        }

        if (pattern.endsWith(QLatin1Char('*'))
            && group.startsWith(pattern.left(pattern.length() - 1))) {
            return true;
        }
    }

    return false;
}

/* accent-color */
struct AccentColorArray
{
    double r = 0.0; // 0-1
    double g = 0.0; // 0-1
    double b = 0.0; // 0-1

    operator QVariant() const { return QVariant::fromValue(*this); }
};
Q_DECLARE_METATYPE(AccentColorArray)

QDBusArgument &operator<<(QDBusArgument &argument, const AccentColorArray &item)
{
    argument.beginStructure();
    argument << item.r << item.g << item.b;
    argument.endStructure();
    return argument;
}

const QDBusArgument &operator>>(const QDBusArgument &argument, AccentColorArray &item)
{
    argument.beginStructure();
    argument >> item.r >> item.g >> item.b;
    argument.endStructure();
    return argument;
}

SettingsPortal::SettingsPortal(QObject *parent)
    : QDBusAbstractAdaptor(parent)
{
    qDBusRegisterMetaType<VariantMapMap>();
    qDBusRegisterMetaType<AccentColorArray>();
    m_colorScheme = readFdoColorScheme().variant().toUInt();
    m_accentColor = currentAccentColor();
    qApp->installEventFilter(this);

    if (QGSettings::isSchemaInstalled(QByteArrayLiteral("org.gnome.desktop.interface"))) {
        m_interfaceSettings = new QGSettings(QByteArrayLiteral("org.gnome.desktop.interface"), QByteArray(), this);
        connect(m_interfaceSettings, &QGSettings::changed, this, [this](const QString &key) {
            for (const auto &item : InterfaceKeys) {
                if (item.first == key || item.second == key) {
                    Q_EMIT SettingChanged(QString::fromLatin1(InterfaceGroup), item.first,
                                          QDBusVariant(m_interfaceSettings->get(item.second)));
                    break;
                }
            }
        });
    }
    if (QGSettings::isSchemaInstalled(QByteArrayLiteral("org.gnome.desktop.wm.preferences"))) {
        m_wmSettings = new QGSettings(QByteArrayLiteral("org.gnome.desktop.wm.preferences"), QByteArray(), this);
        connect(m_wmSettings, &QGSettings::changed, this, [this](const QString &key) {
            for (const auto &item : WmPreferencesKeys) {
                if (item.first == key || item.second == key) {
                    Q_EMIT SettingChanged(QString::fromLatin1(WmPreferencesGroup), item.first,
                                          QDBusVariant(m_wmSettings->get(item.second)));
                    break;
                }
            }
        });
    }

    QDBusConnection bus = QDBusConnection::sessionBus();

    // The Qt palette is only accurate if the DDE platform theme was loaded, which
    // is not guaranteed for a service started by the session bus. Ask the
    // appearance daemon directly on X11; Wayland uses the compositor protocol.
    if (QGuiApplication::platformName() != QLatin1String("wayland")) {
        auto *watcher = new QDBusServiceWatcher(QString::fromLatin1(AppearanceService), bus,
                                                QDBusServiceWatcher::WatchForOwnerChange,
                                                this);
        connect(watcher, &QDBusServiceWatcher::serviceOwnerChanged, this,
                [this](const QString &, const QString &oldOwner, const QString &newOwner) {
                    if (!oldOwner.isEmpty())
                        resetAppearance();
                    if (!newOwner.isEmpty())
                        refreshFromAppearanceService();
                });
        bus.connect(QString::fromLatin1(AppearanceService), QString::fromLatin1(AppearancePath),
                    QString::fromLatin1(AppearanceInterface), QStringLiteral("Changed"),
                    this, SLOT(onAppearanceChanged(QString,QString)));
        refreshFromAppearanceService();
    }
}

void SettingsPortal::resetAppearance()
{
    // Losing either appearance source makes the palette authoritative again.
    ++m_appearanceGeneration;
    m_hasColorScheme = false;
    m_accentSource = AccentSource::Palette;
    m_activeColors.clear();
    onPaletteChanged();
}

void SettingsPortal::refreshFromAppearanceService()
{
    // QDBusInterface introspects synchronously, before its timeout can be set.
    // Discard snapshots from a previous owner and prefer live Changed events.
    const auto generation = ++m_appearanceGeneration;
    auto properties = QDBusMessage::createMethodCall(
            QString::fromLatin1(AppearanceService), QString::fromLatin1(AppearancePath),
            QStringLiteral("org.freedesktop.DBus.Properties"), QStringLiteral("GetAll"));
    properties << QString::fromLatin1(AppearanceInterface);
    querySetting<QVariantMap>(this, properties, [this, generation](const auto &reply) {
        if (generation != m_appearanceGeneration || reply.isError())
            return;
        const QVariantMap values = reply.value();
        const QString theme = values.value(QStringLiteral("GlobalTheme")).toString();
        const QColor accent = QColor::fromString(values.value(QStringLiteral("QtActiveColor")).toString());
        const uint scheme = colorSchemeFromTheme(theme);
        if (!m_hasColorScheme && !theme.isEmpty()) {
            setColorScheme(scheme);
            // A live light/dark pair may have arrived before we knew which
            // half to use. Re-select it without replacing a live QtActiveColor.
            if (m_accentSource == AccentSource::ActiveColors)
                updateAccentFromActiveColors(scheme);
        }
        if (m_accentSource != AccentSource::Palette)
            return;
        if (accent.isValid() && (theme.isEmpty() || scheme == m_colorScheme))
            setAccentColor(accent);
        else if (m_hasColorScheme)
            updateAccentFromActiveColors(m_colorScheme);
    });

    const auto colors = QDBusMessage::createMethodCall(
            QString::fromLatin1(AppearanceService), QString::fromLatin1(AppearancePath),
            QString::fromLatin1(AppearanceInterface), QStringLiteral("GetActiveColors"));
    querySetting<QString>(this, colors, [this, generation](const auto &reply) {
        if (generation != m_appearanceGeneration || reply.isError() || !m_activeColors.isEmpty())
            return;
        m_activeColors = reply.value().split(QLatin1Char(','));
        if (m_accentSource == AccentSource::Palette && m_hasColorScheme)
            updateAccentFromActiveColors(m_colorScheme);
    });
}

void SettingsPortal::onAppearanceChanged(const QString &property, const QString &value)
{
    // The daemon emits both "GlobalTheme"/"QtActiveColor" (XSettings path) and
    // "globaltheme"/"activecolor" (DConfig path), the latter carrying the pair
    // of light and dark active colors.
    const QString key = property.toLower();
    if (key == QLatin1String("globaltheme")) {
        const uint scheme = colorSchemeFromTheme(value);
        setColorScheme(scheme);
        updateAccentFromActiveColors(scheme);
    } else if (key == QLatin1String("qtactivecolor")) {
        const QColor accent = QColor::fromString(value);
        if (accent.isValid())
            setAccentColor(accent);
    } else if (key == QLatin1String("activecolor")) {
        m_activeColors = value.split(QLatin1Char(','));
        updateAccentFromActiveColors(m_colorScheme);
    }
}

void SettingsPortal::updateAccentFromActiveColors(uint scheme)
{
    if (m_activeColors.size() != 2)
        return;

    const QString hex = m_activeColors.at(scheme == PreferDark ? 1 : 0);
    const QColor accent = QColor::fromString(hex);
    if (accent.isValid()) {
        m_accentSource = AccentSource::ActiveColors;
        updateAccentColor(accent);
    }
}

bool SettingsPortal::eventFilter(QObject *obj, QEvent *event)
{
    if (obj == qApp && event->type() == QEvent::ApplicationPaletteChange) {
        // The platform theme can update its palette in the same Wayland
        // dispatch as the native events. Let those values take priority.
        QMetaObject::invokeMethod(this, &SettingsPortal::onPaletteChanged, Qt::QueuedConnection);
    }
    return QDBusAbstractAdaptor::eventFilter(obj, event);
}

QDBusVariant SettingsPortal::Read(const QString &group,
                                  const QString &key,
                                  const QDBusMessage &message)
{
    qCDebug(XdgDesktopDDESetting) << "Read: group " << group << " key " << key;

    if (group == QLatin1String(InterfaceGroup) && m_interfaceSettings) {
        for (const auto &item : InterfaceKeys) {
            if (item.first == key) {
                const QVariant value = m_interfaceSettings->get(item.second);
                if (value.isValid())
                    return QDBusVariant(value);
                break;
            }
        }
    } else if (group == QLatin1String(WmPreferencesGroup) && m_wmSettings) {
        for (const auto &item : WmPreferencesKeys) {
            if (item.first == key) {
                const QVariant value = m_wmSettings->get(item.second);
                if (value.isValid())
                    return QDBusVariant(value);
                break;
            }
        }
    }

    if (group == QLatin1String("org.freedesktop.appearance")) {
        if (key == QLatin1String("color-scheme")) {
            return readFdoColorScheme();
        }
        if (key == QLatin1String("accent-color")) {
            return readAccentColor();
        }
    }

    if (!message.isReplyRequired())
        return {};
    message.setDelayedReply(true);
    QDBusConnection::sessionBus().send(message.createErrorReply(
            QDBusError::UnknownProperty, QStringLiteral("Requested setting is not supported")));
    return {};
}

void SettingsPortal::setColorScheme(uint scheme)
{
    m_hasColorScheme = true;
    updateColorScheme(scheme);
}

void SettingsPortal::updateColorScheme(uint scheme)
{
    if (scheme != m_colorScheme) {
        m_colorScheme = scheme;
        Q_EMIT SettingChanged(QStringLiteral("org.freedesktop.appearance"),
                              QStringLiteral("color-scheme"),
                              QDBusVariant(scheme));
    }
}

void SettingsPortal::setAccentColor(const QColor &color)
{
    m_accentSource = AccentSource::Native;
    updateAccentColor(color);
}

void SettingsPortal::updateAccentColor(const QColor &color)
{
    if (color != m_accentColor) {
        m_accentColor = color;
        Q_EMIT SettingChanged(QStringLiteral("org.freedesktop.appearance"),
                              QStringLiteral("accent-color"),
                              readAccentColor());
    }
}

void SettingsPortal::onPaletteChanged()
{
    if (!m_hasColorScheme) {
        updateColorScheme(readFdoColorScheme().variant().toUInt());
        if (m_accentSource == AccentSource::ActiveColors)
            updateAccentFromActiveColors(m_colorScheme);
    }
    if (m_accentSource == AccentSource::Palette)
        updateAccentColor(paletteAccentColor());
}

VariantMapMap SettingsPortal::ReadAll(const QStringList &groups)
{
    return nativeSettings(groups);
}

VariantMapMap SettingsPortal::nativeSettings(const QStringList &groups) const
{
    VariantMapMap result;

    const auto fillGroup = [&result, &groups](const QString &group,
                                               QGSettings *settings,
                                               const QList<PassthroughKey> &keys) {
        if (!settings || !groupMatches(group, groups))
            return;
        QVariantMap map;
        const QStringList availableKeys = settings->keys();
        for (const auto &item : keys) {
            if (availableKeys.contains(item.second))
                map.insert(item.first, settings->get(item.second));
        }
        result.insert(group, map);
    };
    fillGroup(QString::fromLatin1(InterfaceGroup), m_interfaceSettings, InterfaceKeys);
    fillGroup(QString::fromLatin1(WmPreferencesGroup), m_wmSettings, WmPreferencesKeys);

    if (groupMatches(QStringLiteral("org.freedesktop.appearance"), groups)) {
        QVariantMap appearanceSettings;
        appearanceSettings.insert(QStringLiteral("color-scheme"), readFdoColorScheme().variant());
        appearanceSettings.insert(QStringLiteral("accent-color"), readAccentColor().variant());

        result.insert(QStringLiteral("org.freedesktop.appearance"), appearanceSettings);
    }
    return result;
}

QDBusVariant SettingsPortal::readFdoColorScheme() const
{
    if (m_hasColorScheme)
        return QDBusVariant(m_colorScheme);

    const QPalette palette = QApplication::palette();
    const int windowBackgroundGray = qGray(palette.window().color().rgb());

    uint result = NoPreference; // no preference

    if (windowBackgroundGray < 192) {
        result = PreferDark; // prefer dark
    } else {
        result = PreferLight; // prefer light
    }

    return QDBusVariant(result);
}

QColor SettingsPortal::paletteAccentColor() const
{
    return qGuiApp->palette().highlight().color();
}

QColor SettingsPortal::currentAccentColor() const
{
    return m_accentSource == AccentSource::Palette ? paletteAccentColor() : m_accentColor;
}

QDBusVariant SettingsPortal::readAccentColor() const
{
    const QColor accent = currentAccentColor();
    return QDBusVariant(
            AccentColorArray{ accent.redF(), accent.greenF(), accent.blueF() });
}
