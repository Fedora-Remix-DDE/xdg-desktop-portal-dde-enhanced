// SPDX-FileCopyrightText: 2025 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#include "amhelper.h"
#include "loggings.h"

#include <QDBusInterface>
#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusPendingCallWatcher>
#include <QDBusPendingReply>
#include <QDBusReply>
#include <QDBusMetaType>
#include <QDBusVariant>

#include <DUtil>

#include <utility>

static const QString AM_DBUS_SERVICE = "org.desktopspec.ApplicationManager1";
static const QString AM_DBUS_APPLICATION_INTERFACE = "org.desktopspec.ApplicationManager1.Application";
static const QString DESKTOP_ENTRY_ICON_KEY = "Desktop Entry";
static const QString DEFAULT_KEY = "default";
static QString locale = QLocale::system().name();
static QString DEFAULT_ICON = "application-default-icon";

namespace AMHelpers
{

QString getLocaleOrDefaultValue(const QStringMap &value,
                                const QString &targetKey,
                                const QString &fallbackKey)
{
    const QString targetValue = value.value(targetKey);
    const QString fallbackValue = value.value(fallbackKey);
    return !targetValue.isEmpty() ? targetValue : fallbackValue;
}

void infoFromAMAsync(const QString &appID,
                     QObject *context,
                     std::function<void(QString name, QString icon)> callback)
{
    if (!context || !callback) {
        return;
    }

    if (appID.isEmpty()) {
        callback({}, DEFAULT_ICON);
        return;
    }

    const QString path = "/org/desktopspec/ApplicationManager1/"
            + DUtil::escapeToObjectPath(appID);
    QDBusMessage message = QDBusMessage::createMethodCall(
            AM_DBUS_SERVICE,
            path,
            QStringLiteral("org.freedesktop.DBus.Properties"),
            QStringLiteral("GetAll"));
    message << AM_DBUS_APPLICATION_INTERFACE;

    auto *watcher = new QDBusPendingCallWatcher(
            QDBusConnection::sessionBus().asyncCall(message),
            context);
    QObject::connect(watcher,
                     &QDBusPendingCallWatcher::finished,
                     context,
                     [appID, callback = std::move(callback)](QDBusPendingCallWatcher *watcher) mutable {
        QString name = appID;
        QString icon = DEFAULT_ICON;

        const QDBusPendingReply<QVariantMap> reply = *watcher;
        if (reply.isError()) {
            qCDebug(PORTAL_COMMON) << "failed to get application info asynchronously:"
                                   << reply.error().message();
        } else {
            const QVariantMap properties = reply.value();
            const QVariant nameProperty = properties.value(QStringLiteral("Name"));
            if (nameProperty.isValid()) {
                if (nameProperty.metaType() == QMetaType::fromType<QDBusArgument>()) {
                    const QString resolvedName = getLocaleOrDefaultValue(
                            qdbus_cast<QStringMap>(nameProperty),
                            locale,
                            DEFAULT_KEY);
                    if (!resolvedName.isEmpty()) {
                        name = resolvedName;
                    }
                } else if (nameProperty.canConvert<QString>()) {
                    const QString resolvedName = nameProperty.toString();
                    if (!resolvedName.isEmpty()) {
                        name = resolvedName;
                    }
                }
            }

            const QVariant iconsProperty = properties.value(QStringLiteral("Icons"));
            if (iconsProperty.isValid()) {
                if (iconsProperty.metaType() == QMetaType::fromType<QDBusArgument>()) {
                    const QString resolvedIcon = getLocaleOrDefaultValue(
                            qdbus_cast<QStringMap>(iconsProperty),
                            DESKTOP_ENTRY_ICON_KEY,
                            DEFAULT_ICON);
                    if (!resolvedIcon.isEmpty()) {
                        icon = resolvedIcon;
                    }
                } else if (iconsProperty.canConvert<QString>()) {
                    const QString resolvedIcon = iconsProperty.toString();
                    if (!resolvedIcon.isEmpty()) {
                        icon = resolvedIcon;
                    }
                }
            }
        }

        watcher->deleteLater();
        callback(std::move(name), std::move(icon));
    });
}

void nameFromAMAsync(const QString &appID,
                     QObject *context,
                     std::function<void(QString)> callback)
{
    if (!context || !callback) {
        return;
    }

    if (appID.isEmpty()) {
        callback(appID);
        return;
    }

    const QString path = "/org/desktopspec/ApplicationManager1/" + DUtil::escapeToObjectPath(appID);
    QDBusMessage message = QDBusMessage::createMethodCall(
            AM_DBUS_SERVICE,
            path,
            QStringLiteral("org.freedesktop.DBus.Properties"),
            QStringLiteral("Get"));
    message << AM_DBUS_APPLICATION_INTERFACE << QStringLiteral("Name");

    auto *watcher = new QDBusPendingCallWatcher(
            QDBusConnection::sessionBus().asyncCall(message),
            context);
    QObject::connect(watcher,
                     &QDBusPendingCallWatcher::finished,
                     context,
                     [appID, callback = std::move(callback)](QDBusPendingCallWatcher *watcher) mutable {
        QString name = appID;
        const QDBusPendingReply<QDBusVariant> reply = *watcher;
        if (reply.isError()) {
            qCDebug(PORTAL_COMMON) << "failed to get Name property asynchronously:"
                                   << reply.error().message();
        } else {
            const QString resolvedName = getLocaleOrDefaultValue(
                    qdbus_cast<QStringMap>(reply.value().variant()),
                    locale,
                    DEFAULT_KEY);
            if (!resolvedName.isEmpty()) {
                name = resolvedName;
            }
        }

        watcher->deleteLater();
        callback(std::move(name));
    });
}

}
