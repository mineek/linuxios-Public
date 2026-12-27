// The first-run wizard. The app has already told us the language, region and
// time zone of the device, so most pages only need a tap.
#include <QFile>
#include <QGuiApplication>
#include <QLocale>
#include <QProcess>
#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QQuickStyle>
#include <QRegularExpression>
#include <QTimeZone>
#include <QVariant>
#include <algorithm>
#include <unistd.h>

class Setup : public QObject {
    Q_OBJECT
    Q_PROPERTY(QVariantList languages MEMBER m_languages CONSTANT)
    Q_PROPERTY(QVariantList layouts MEMBER m_layouts CONSTANT)
    Q_PROPERTY(QStringList zones MEMBER m_zones CONSTANT)
    Q_PROPERTY(int language MEMBER m_language CONSTANT)
    Q_PROPERTY(int layout MEMBER m_layout CONSTANT)
    Q_PROPERTY(int zone MEMBER m_zone CONSTANT)
    Q_PROPERTY(bool busy READ busy NOTIFY busyChanged)
    Q_PROPERTY(QString error MEMBER m_error NOTIFY busyChanged)
public:
    Setup() {
        QFile hints(QStringLiteral("/run/linuxios/device"));
        QHash<QString, QString> device;
        if (hints.open(QFile::ReadOnly))
            for (const QString &line : QString::fromUtf8(hints.readAll()).split(u'\n'))
                if (qsizetype eq = line.indexOf(u'='); eq > 0) device[line.left(eq)] = line.mid(eq + 1);
        const QString want = device.value(QStringLiteral("LANG"), QStringLiteral("en_US"));

        QFile supported(QStringLiteral("/usr/share/i18n/SUPPORTED"));
        if (supported.open(QFile::ReadOnly))
            for (const QString &line : QString::fromUtf8(supported.readAll()).split(u'\n')) {
                static const QRegularExpression re(QStringLiteral("^(\\w+)\\.UTF-8 "));
                const auto m = re.match(line);
                if (!m.hasMatch()) continue;
                const QLocale l(m.captured(1));
                if (l.language() == QLocale::C || l.nativeLanguageName().isEmpty() || l.name() != m.captured(1)) continue;
                QString name = l.nativeLanguageName();
                name[0] = name[0].toUpper();
                m_languages << QVariantMap{{QStringLiteral("id"), m.captured(1)},
                    {QStringLiteral("name"), name + QStringLiteral(" (") + l.nativeTerritoryName() + u')'}};
            }
        std::sort(m_languages.begin(), m_languages.end(), [](const QVariant &a, const QVariant &b) {
            return QString::localeAwareCompare(a.toMap()[QStringLiteral("name")].toString(), b.toMap()[QStringLiteral("name")].toString()) < 0; });
        m_language = find(m_languages, want, find(m_languages, QStringLiteral("en_US"), 0));

        QFile rules(QStringLiteral("/usr/share/X11/xkb/rules/evdev.lst"));
        bool in = false;
        if (rules.open(QFile::ReadOnly))
            for (const QString &line : QString::fromUtf8(rules.readAll()).split(u'\n')) {
                if (line.startsWith(u'!')) { in = line.contains(QLatin1String("layout")); continue; }
                const QString t = line.trimmed();
                const qsizetype sp = t.indexOf(u' ');
                if (in && sp > 0 && t.left(sp) != QLatin1String("custom"))
                    m_layouts << QVariantMap{{QStringLiteral("id"), t.left(sp)}, {QStringLiteral("name"), t.mid(sp).trimmed()}};
            }
        std::sort(m_layouts.begin(), m_layouts.end(), [](const QVariant &a, const QVariant &b) {
            return a.toMap()[QStringLiteral("name")].toString() < b.toMap()[QStringLiteral("name")].toString(); });
        const int us = find(m_layouts, QStringLiteral("us"), 0);
        m_layout = find(m_layouts, device.value(QStringLiteral("KEYBOARD")), us);

        for (const QByteArray &id : QTimeZone::availableTimeZoneIds())
            if (id.contains('/') && !id.startsWith("Etc/") && !id.startsWith("SystemV/")) m_zones << QString::fromLatin1(id);
        m_zones << QStringLiteral("Etc/UTC");
        m_zone = std::max<int>(0, m_zones.indexOf(device.value(QStringLiteral("TZ"), QStringLiteral("Etc/UTC"))));
    }
    bool busy() const { return m_process.state() != QProcess::NotRunning; }

    Q_INVOKABLE QString userNameFor(const QString &full) const {
        QString s = full.normalized(QString::NormalizationForm_D).toLower().section(u' ', 0, 0);
        static const QRegularExpression bad(QStringLiteral("[^a-z0-9_-]")), lead(QStringLiteral("^[^a-z]+"));
        return s.remove(bad).remove(lead).left(31);
    }
    Q_INVOKABLE bool validUserName(const QString &s) const {
        static const QRegularExpression ok(QStringLiteral("^[a-z][a-z0-9_-]{0,30}$"));
        if (!ok.match(s).hasMatch()) return false;
        QFile passwd(QStringLiteral("/etc/passwd"));
        return !passwd.open(QFile::ReadOnly) || !QString::fromUtf8(passwd.readAll()).contains(QRegularExpression(QStringLiteral("(?m)^") + s + u':'));
    }
    Q_INVOKABLE void apply(int language, int layout, int zone, const QString &full, const QString &user, const QString &password, bool dark) {
        m_error.clear();
        connect(&m_process, &QProcess::finished, this, [this](int code) {
            if (code == 0) { QCoreApplication::exit(0); return; }
            m_error = QString::fromUtf8(m_process.readAllStandardError()).trimmed().section(u'\n', -1);
            if (m_error.isEmpty()) m_error = QStringLiteral("Setup stopped with code %1").arg(code);
            Q_EMIT busyChanged();
        }, Qt::SingleShotConnection);
        QString name = full;
        name.remove(u':').remove(u',').remove(u'\n');
        m_process.start(QStringLiteral("/usr/lib/linuxios/apply-setup"), {m_languages[language].toMap()[QStringLiteral("id")].toString(),
            m_layouts[layout].toMap()[QStringLiteral("id")].toString(), m_zones[zone], user, name, dark ? QStringLiteral("dark") : QStringLiteral("light")});
        m_process.write(password.toUtf8() + '\n');    // not on the command line
        m_process.closeWriteChannel();
        Q_EMIT busyChanged();
    }
Q_SIGNALS:
    void busyChanged();
private:
    static int find(const QVariantList &l, const QString &id, int otherwise) {
        for (int i = 0; i < l.size(); i++) if (l[i].toMap()[QStringLiteral("id")] == id) return i;
        return otherwise;
    }
    QVariantList m_languages, m_layouts;
    QStringList m_zones;
    int m_language = 0, m_layout = 0, m_zone = 0;
    QProcess m_process;
    QString m_error;
};

int main(int argc, char **argv) {
    QGuiApplication app(argc, argv);
    app.setApplicationDisplayName(QStringLiteral("Set up Debian"));
    app.setDesktopFileName(QStringLiteral("linuxios-setup"));
    if (qEnvironmentVariableIsEmpty("QT_QUICK_CONTROLS_STYLE")) QQuickStyle::setStyle(QStringLiteral("org.kde.desktop"));
    Setup setup;
    QQmlApplicationEngine engine;
    engine.rootContext()->setContextProperty(QStringLiteral("setup"), &setup);
    engine.load(QUrl(QStringLiteral("qrc:/Main.qml")));
    return engine.rootObjects().isEmpty() ? 1 : app.exec();
}
#include "main.moc"
