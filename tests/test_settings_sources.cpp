// SPDX-FileCopyrightText: 2026 Fedora Remix DDE contributors
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#include "dbushelpers.h"
#include "settings.h"

#include <QApplication>
#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusPendingReply>
#include <QDBusVirtualObject>
#include <QSignalSpy>
#include <QTest>

namespace {
const QString Appearance = QStringLiteral("org.freedesktop.appearance");
const QString Interface = QStringLiteral("org.gnome.desktop.interface");
const QString Scheme = QStringLiteral("color-scheme");
const QString Accent = QStringLiteral("accent-color");
const QString Theme = QStringLiteral("gtk-theme");
const QString PortalPath = QStringLiteral("/org/freedesktop/portal/desktop");
const QString Settings = QStringLiteral("org.freedesktop.impl.portal.Settings");
const QString Daemon = QStringLiteral("org.deepin.dde.Appearance1");
const QString DaemonPath = QStringLiteral("/org/deepin/dde/Appearance1");

QColor decodeAccent(const QVariant &value)
{
    const auto rgb = value.value<QDBusArgument>();
    if (rgb.currentSignature() != QLatin1String("(ddd)"))
        return {};
    double r, g, b;
    rgb.beginStructure();
    rgb >> r >> g >> b;
    rgb.endStructure();
    return QColor::fromRgbF(r, g, b);
}

class Providers : public QDBusVirtualObject
{
public:
    bool stallGtk = false;
    bool delayProperties = false;
    QDBusMessage pendingProperties;
    int gtkReads = 0;

    QString introspect(const QString &) const override { return {}; }
    bool handleMessage(const QDBusMessage &call, const QDBusConnection &bus) override
    {
        if (call.path() == DaemonPath) {
            if (call.member() == QLatin1String("GetActiveColors"))
                return bus.send(call.createReply(QStringLiteral("#ff0000,#0000ff")));
            if (call.member() != QLatin1String("GetAll"))
                return false;
            if (delayProperties) {
                pendingProperties = call;
                return true;
            }
            return bus.send(call.createReply(QVariantMap{{"GlobalTheme", "custom.dark"},
                                                         {"QtActiveColor", "#0000ff"}}));
        }
        if (call.interface() != Settings)
            return false;
        ++gtkReads;
        if (stallGtk)
            return true;
        if (call.member() == QLatin1String("ReadAll")) {
            // Deliberately overlap both native keys and over-return namespaces.
            const VariantMapMap data{{Appearance, {{Scheme, 0u}, {Accent, "wrong"}, {"contrast", 1u}}},
                                     {Interface, {{Theme, "deepin"}}}};
            return bus.send(call.createReply(QVariant::fromValue(data)));
        }
        if (call.arguments().value(1) == Theme)
            return bus.send(call.createReply(QVariant::fromValue(QDBusVariant("deepin"))));
        return bus.send(call.createErrorReply(QDBusError::UnknownProperty, "Unknown setting"));
    }
};
} // namespace

class SettingsSourcesTest : public QObject
{
    Q_OBJECT

    QDBusConnection bus = QDBusConnection::sessionBus();
    QDBusConnection peer = QDBusConnection::connectToBus(QDBusConnection::SessionBus, "providers");
    Providers providers;
    QObject desktop;
    SettingsPortal *portal = nullptr;

    QDBusPendingCall call(const QString &method, const QVariantList &args)
    {
        auto msg = QDBusMessage::createMethodCall(bus.baseService(), PortalPath, Settings, method);
        msg.setArguments(args);
        return peer.asyncCall(msg, 3500);
    }

    uint scheme() const { return portal->Read(Appearance, Scheme, {}).variant().toUInt(); }

    void gtkChanged(const QString &group, const QString &key, const QVariant &value)
    {
        auto msg = QDBusMessage::createSignal(PortalPath, Settings, "SettingChanged");
        msg << group << key << QVariant::fromValue(QDBusVariant(value));
        QVERIFY(peer.send(msg));
    }

private Q_SLOTS:
    void initTestCase()
    {
        auto palette = qApp->palette();
        palette.setColor(QPalette::Window, Qt::white);
        palette.setColor(QPalette::Highlight, Qt::green);
        qApp->setPalette(palette);
        QVERIFY(peer.registerVirtualObject(PortalPath, &providers));
        QVERIFY(peer.registerVirtualObject(DaemonPath, &providers));
        QVERIFY(peer.registerService("org.freedesktop.impl.portal.desktop.gtk"));
        QVERIFY(peer.registerService(Daemon));
        portal = new SettingsPortal(&desktop);
        QVERIFY(bus.registerObject(PortalPath, &desktop, QDBusConnection::ExportAdaptors));
        QTRY_COMPARE(scheme(), uint(SettingsPortal::PreferDark));
    }

    void readAndMerge()
    {
        QDBusPendingReply<QDBusVariant> native = call("Read", {Appearance, Scheme});
        QTRY_VERIFY(native.isFinished());
        QCOMPARE(native.value().variant(), QVariant(1u));
        QCOMPARE(providers.gtkReads, 0);
        QDBusPendingReply<QDBusVariant> gtk = call("Read", {Interface, Theme});
        QTRY_VERIFY(gtk.isFinished());
        QCOMPARE(gtk.value().variant().toString(), QStringLiteral("deepin"));
        QDBusPendingReply<QDBusVariant> missing = call("Read", {Interface, "missing"});
        QTRY_VERIFY(missing.isFinished());
        QCOMPARE(missing.error().type(), QDBusError::UnknownProperty);

        for (const auto &groups : {QStringList{}, QStringList{""}, QStringList{"org.*"},
                                   QStringList{"org.freedesktop.*"}, QStringList{Interface}}) {
            QDBusPendingReply<VariantMapMap> reply = call("ReadAll", {groups});
            QTRY_VERIFY(reply.isFinished());
            QVERIFY2(!reply.isError(), qPrintable(reply.error().message()));
            const auto data = reply.value();
            QCOMPARE(data.contains(Appearance), !groups.contains(Interface));
            QCOMPARE(data.contains(Interface), !groups.contains("org.freedesktop.*"));
            if (data.contains(Interface))
                QCOMPARE(data[Interface][Theme].toString(), QStringLiteral("deepin"));
            if (data.contains(Appearance)) {
                const auto values = data[Appearance];
                QCOMPARE(values[Scheme], QVariant(1u));
                QCOMPARE(values["contrast"], QVariant(1u));
                QCOMPARE(decodeAccent(values[Accent]), QColor(Qt::blue));
            }
        }
    }

    void filterConflictingChanges()
    {
        QSignalSpy changes(portal, &SettingsPortal::SettingChanged);
        gtkChanged(Appearance, Scheme, 0u);
        gtkChanged(Appearance, Accent, "wrong");
        gtkChanged(Interface, Theme, "deepin-dark");
        QTRY_COMPARE(changes.size(), 1);
        QCOMPARE(changes.first().at(0).toString(), Interface);
        QCOMPARE(changes.first().at(1).toString(), Theme);
        QCOMPARE(scheme(), uint(SettingsPortal::PreferDark));
    }

    void stalledGtkDoesNotBlockNativeReads()
    {
        const int before = providers.gtkReads;
        providers.stallGtk = true;
        QDBusPendingReply<VariantMapMap> all = call("ReadAll", {QStringList{}});
        QTRY_VERIFY(providers.gtkReads > before);
        QDBusPendingReply<QDBusVariant> native = call("Read", {Appearance, Scheme});
        QTRY_VERIFY(native.isFinished());
        QCOMPARE(native.value().variant(), QVariant(1u));
        QVERIFY(!all.isFinished());
        QTRY_VERIFY(all.isFinished());
        QVERIFY(!all.isError());
        QCOMPARE(all.value().keys(), QStringList{Appearance});
        QCOMPARE(all.value()[Appearance][Scheme], QVariant(1u));
        providers.stallGtk = false;
    }

    void sourceLossAndRestart()
    {
        QSignalSpy changes(portal, &SettingsPortal::SettingChanged);
        QVERIFY(peer.unregisterService(Daemon));
        QTRY_COMPARE(scheme(), uint(SettingsPortal::PreferLight));
        QCOMPARE(changes.size(), 2);
        providers.delayProperties = true;
        QVERIFY(peer.registerService(Daemon));
        QTRY_COMPARE(providers.pendingProperties.type(), QDBusMessage::MethodCallMessage);
        auto change = QDBusMessage::createSignal(DaemonPath, Daemon, "Changed");
        change << QStringLiteral("globaltheme") << QStringLiteral("custom.dark");
        QVERIFY(peer.send(change));
        QTRY_COMPARE(scheme(), uint(SettingsPortal::PreferDark));
        QVERIFY(peer.unregisterService(Daemon));
        QTRY_COMPARE(scheme(), uint(SettingsPortal::PreferLight));
        QVERIFY(peer.send(providers.pendingProperties.createReply(QVariantMap{{"GlobalTheme", "custom.dark"}})));
        // A subsequent signal is a barrier for the stale reply on the same connection.
        changes.clear();
        gtkChanged(Interface, Theme, "deepin");
        QTRY_VERIFY(!changes.isEmpty());
        QCOMPARE(changes.first().at(0).toString(), Interface);
        QCOMPARE(scheme(), uint(SettingsPortal::PreferLight));
        providers.delayProperties = false;
        QVERIFY(peer.registerService(Daemon));
        QTRY_COMPARE(scheme(), uint(SettingsPortal::PreferDark));
    }

    void liveColorsBeforeInitialTheme()
    {
        QVERIFY(peer.unregisterService(Daemon));
        QTRY_COMPARE(scheme(), uint(SettingsPortal::PreferLight));
        providers.pendingProperties = {};
        providers.delayProperties = true;
        QVERIFY(peer.registerService(Daemon));
        QTRY_COMPARE(providers.pendingProperties.type(), QDBusMessage::MethodCallMessage);
        auto pair = QDBusMessage::createSignal(DaemonPath, Daemon, "Changed");
        pair << QStringLiteral("activecolor") << QStringLiteral("#ff0000,#00ffff");
        QVERIFY(peer.send(pair));
        const QVariantMap snapshot{{"GlobalTheme", "custom.dark"}, {"QtActiveColor", "#0000ff"}};
        QVERIFY(peer.send(providers.pendingProperties.createReply(snapshot)));
        providers.delayProperties = false;
        QTRY_COMPARE(scheme(), uint(SettingsPortal::PreferDark));
        QDBusPendingReply<QDBusVariant> accent = call("Read", {Appearance, Accent});
        QTRY_VERIFY(accent.isFinished());
        QCOMPARE(decodeAccent(accent.value().variant()), QColor(Qt::cyan));
    }

    void paletteDuringBinding()
    {
        QVERIFY(peer.unregisterService(Daemon));
        QTRY_COMPARE(scheme(), uint(SettingsPortal::PreferLight));
        QSignalSpy changes(portal, &SettingsPortal::SettingChanged);
        const auto original = qApp->palette();
        auto palette = original;
        palette.setColor(QPalette::Highlight, Qt::yellow);
        qApp->setPalette(palette);
        QTRY_COMPARE(changes.size(), 1);
        QCOMPARE(changes.first().at(1).toString(), Accent);

        // The platform theme may handle the same batch of events first.
        // Report only the final native values, including an already-dark
        // window palette and a different native accent.
        changes.clear();
        palette.setColor(QPalette::Window, Qt::black);
        palette.setColor(QPalette::Highlight, Qt::red);
        qApp->setPalette(palette);
        portal->setColorScheme(SettingsPortal::PreferDark);
        portal->setAccentColor(Qt::blue);
        QCoreApplication::sendPostedEvents(portal, QEvent::MetaCall);
        QCOMPARE(changes.size(), 2);
        QCOMPARE(changes.at(0).at(1).toString(), Scheme);
        QCOMPARE(changes.at(1).at(1).toString(), Accent);
        qApp->setPalette(original);
        QCoreApplication::sendPostedEvents(portal, QEvent::MetaCall);
        QCOMPARE(changes.size(), 2);
        QCOMPARE(scheme(), uint(SettingsPortal::PreferDark));
        portal->resetAppearance();
        QCOMPARE(changes.size(), 4);
        QCOMPARE(scheme(), uint(SettingsPortal::PreferLight));
        QVERIFY(peer.registerService(Daemon));
        QTRY_COMPARE(scheme(), uint(SettingsPortal::PreferDark));
    }
};

QTEST_MAIN(SettingsSourcesTest)
#include "test_settings_sources.moc"
