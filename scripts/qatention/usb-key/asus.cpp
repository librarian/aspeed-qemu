// SPDX-License-Identifier: GPL-2.0-or-later
/* Exercise QATENtion's controls in the isolated ASPEED lab. */
#include "core/media.h"
#include "core/session.h"

#include <QCoreApplication>
#include <QFile>
#include <QImage>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSocketNotifier>
#include <QSslConfiguration>
#include <iostream>

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    std::string line;
    const bool smci = argc == 3 && std::string(argv[2]) == "--supermicro";
    if ((!smci && argc != 2) || !std::getline(std::cin, line)) {
        return 1;
    }
    if (!smci) {
        QFile ca("chain.pem");
        if (!ca.open(QIODevice::ReadOnly)) {
            return 1;
        }
        auto ssl = QSslConfiguration::defaultConfiguration();
        ssl.addCaCertificates(QSslCertificate::fromDevice(&ca));
        QSslConfiguration::setDefaultConfiguration(ssl);
    }
    auto auth = QJsonDocument::fromJson(QByteArray::fromStdString(line)).object();

    aten::Media media;
    aten::Session session;
    bool standbyFrame = false;
    bool connected = false;
    int previous = -1;
    QString shareStatus;
    bool loggedOut = false;
    bool green = false, blue = false;
    QObject::connect(&session, &aten::Session::logoutResult, &app,
                     [&](int, bool ok) { loggedOut = ok; });
    QObject::connect(&session, &aten::Session::frameReady, &app,
                     [&](const QImage &frame) {
        if (!smci || blue) {
            return;
        }
        // Keep the first standby image on screen. Polling the splash during
        // the first switch to live VGA can close the emulated BMC's viewer.
        if (!standbyFrame && frame.size() == QSize(800, 600)) {
            standbyFrame = true;
            session.setStreaming(false, 100, 5);
            std::cout << "standby-frame" << std::endl;
            return;
        }
        if (frame.size() != QSize(640, 480)) {
            return;
        }
        // The guest clears the VGA console twice. Ignore the text cursor.
        for (int y = 16; y < 480; y += 32) {
            for (int x = 16; x < 640; x += 32) {
                QRgb p = frame.pixel(x, y);
                int target = green ? qBlue(p) : qGreen(p);
                int other = green ? qGreen(p) : qBlue(p);
                if (target < 100 || qRed(p) + other > 50) {
                    return;
                }
            }
        }
        std::cout << (green ? "blue" : "green") << std::endl;
        blue = green;
        green = true;
    });
    QObject::connect(&session, &aten::Session::stateChanged, &app, [&] {
        if (connected && !session.connected()) {
            app.exit(1);
        }
        if (session.powerControls() && session.webMedia() &&
            session.supermicroConsole() == smci) {
            connected = true;
            if (session.sharedIsoControls() && shareStatus != session.sharedIsoStatus()) {
                shareStatus = session.sharedIsoStatus();
                std::cout << shareStatus.toStdString() << std::endl;
            }
            int state = session.hostPower();
            if (state != previous) {
                previous = state;
                if (standbyFrame && !green && state == 1) {
                    session.setStreaming(true, 100, 5);
                }
                std::cout << "state " << state << std::endl;
            }
        }
    });
    QObject::connect(&session, &aten::Session::powerResult, &app, [](const QString &msg) {
        std::cout << msg.toStdString() << std::endl;
    });
    QObject::connect(&media, &aten::Media::changed, &app, [&] {
        std::cout << "media " << media.status().toStdString() << std::endl;
    });
    QSocketNotifier input(0, QSocketNotifier::Read);
    QObject::connect(&input, &QSocketNotifier::activated, &app, [&] {
        if (!std::getline(std::cin, line)) {
            app.quit();
        } else if (!connected) {
            app.exit(1);
        } else if (line == "press" || line == "release") {
            session.key(0x2c, line == "press");
        } else if (line == "move" || line == "click" || line == "up") {
            session.pointer(line == "move" ? 100 : 320, line == "move" ? 80 : 240,
                            line == "click" ? 1 : 0);
        } else if ((line == "mount" || line == "unmount") &&
                   session.sharedIsoControls()) {
            session.setSharedIsoMounted(line == "mount");
        } else if (line == "mount" && session.mediaControls()) {
            session.mountMedia(media, "test.iso");
        } else if (line == "unmount") {
            media.unmount();
        } else if (line.size() == 1 && line[0] >= '0' && line[0] <= '3') {
            session.power(line[0] - '0');
        } else {
            app.exit(1);
        }
    });
    session.open({
        {"host", smci ? "127.0.0.1" : "169.254.0.17"}, {"webPort", QString(argv[1]).toInt()},
        {"user", auth["username"].toString()}, {"password", auth["password"].toString()},
        {"autoReconnect", false}, {"allowUntrusted", smci},
    });
    int result = app.exec();
    if (result) {
        std::cerr << "Client failed: " << session.status().toStdString() << std::endl;
    }
    connected = false;
    media.unmount();
    session.close();
    aten::Session::waitForShutdown({&session});
    return result || (smci && !loggedOut);
}
