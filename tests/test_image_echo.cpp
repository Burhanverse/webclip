#include <QtTest/QtTest>
#include <QTcpServer>
#include <QTcpSocket>
#include <QClipboard>
#include <QGuiApplication>
#include <QImage>
#include <QBuffer>
#include <QPainter>
#include <QSignalSpy>
#include <QCoreApplication>
#include <QThread>
#include <atomic>
#include <memory>
#include <vector>

#include "gui/controllers/image_echo_guard.hpp"
#include "gui/controllers/webclip_controller.hpp"
#include "clipboard/clipboard.hpp"

using namespace webclip;

namespace {

QByteArray makeTestPng(int width, int height, const QColor& bg, const QColor& accent, bool withAlpha = false) {
    QImage img(width, height, withAlpha ? QImage::Format_ARGB32 : QImage::Format_RGB32);
    img.fill(bg);
    QPainter p(&img);
    p.fillRect(width / 8, height / 8, width / 2, height / 3, accent);
    p.fillRect(width / 2, height / 2, width / 3, height / 3, QColor(240, 200, 40));
    p.end();
    QByteArray out;
    QBuffer buf(&out);
    buf.open(QIODevice::WriteOnly);
    img.save(&buf, "PNG");
    return out;
}

QByteArray reencodeAsJpeg(const QByteArray& pngBytes, int quality = 80) {
    QImage img;
    img.loadFromData(pngBytes);
    QByteArray out;
    QBuffer buf(&out);
    buf.open(QIODevice::WriteOnly);
    img.save(&buf, "JPEG", quality);
    return out;
}

class FakePortalServer : public QObject {
    Q_OBJECT
public:
    explicit FakePortalServer(QObject* parent = nullptr) : QObject(parent) {
        connect(&server_, &QTcpServer::newConnection, this, &FakePortalServer::onNewConnection);
    }

    bool start() {
        return server_.listen(QHostAddress::LocalHost, 0);
    }

    int port() const {
        return static_cast<int>(server_.serverPort());
    }

    void stop() {
        for (QTcpSocket* s : sseClients_) {
            if (s) {
                s->disconnect(this);
                s->close();
                s->deleteLater();
            }
        }
        sseClients_.clear();
        for (QTcpSocket* s : allSockets_) {
            if (s) {
                s->disconnect(this);
                s->close();
                s->deleteLater();
            }
        }
        allSockets_.clear();
        server_.close();
    }

    void broadcastImageSse(const QByteArray& bytes, const QString& mime, const QString& clipId) {
        QByteArray b64 = bytes.toBase64();
        QByteArray json = "{\"type\":\"image\",\"kind\":\"image\",\"hasImage\":true,\"mimeType\":\""
            + mime.toUtf8() + "\",\"data\":\"data:" + mime.toUtf8() + ";base64," + b64
            + "\",\"source\":\"phone\",\"clipId\":\"" + clipId.toUtf8() + "\"}";
        sendSseEvent("clipboard", json);
    }

    void broadcastTextSse(const QString& text, const QString& clipId) {
        QString escaped = text;
        escaped.replace('\\', "\\\\").replace('"', "\\\"");
        QByteArray json = "{\"type\":\"text\",\"kind\":\"text\",\"text\":\"" + escaped.toUtf8()
            + "\",\"source\":\"phone\",\"clipId\":\"" + clipId.toUtf8() + "\"}";
        sendSseEvent("clipboard", json);
    }

    int clipboardPostCount() const { return clipboardPostCount_.load(); }
    int imagePostCount() const { return imagePostCount_.load(); }
    int textPostCount() const { return textPostCount_.load(); }
    bool hasSseClient() const { return !sseClients_.isEmpty(); }

    void resetCounts() {
        clipboardPostCount_.store(0);
        imagePostCount_.store(0);
        textPostCount_.store(0);
    }

private slots:
    void onNewConnection() {
        while (server_.hasPendingConnections()) {
            QTcpSocket* socket = server_.nextPendingConnection();
            allSockets_.append(socket);
            auto buf = std::make_shared<QByteArray>();
            connect(socket, &QTcpSocket::readyRead, this, [this, socket, buf]() {
                buf->append(socket->readAll());
                processBuffer(socket, *buf);
            });
            connect(socket, &QTcpSocket::disconnected, this, [this, socket]() {
                allSockets_.removeAll(socket);
                sseClients_.removeAll(socket);
                socket->deleteLater();
            });
        }
    }

private:
    void sendSseEvent(const QByteArray& eventName, const QByteArray& data) {
        QByteArray frame = "event: " + eventName + "\r\ndata: " + data + "\r\n\r\n";
        for (QTcpSocket* s : sseClients_) {
            if (s && s->state() == QAbstractSocket::ConnectedState) {
                s->write(frame);
                s->flush();
            }
        }
    }

    void processBuffer(QTcpSocket* socket, QByteArray& buf) {
        for (;;) {
            int hdrEnd = buf.indexOf("\r\n\r\n");
            if (hdrEnd < 0) return;

            QByteArray headerBlock = buf.left(hdrEnd);
            QList<QByteArray> lines = headerBlock.split('\n');
            if (lines.isEmpty()) {
                buf.remove(0, hdrEnd + 4);
                return;
            }
            QByteArray requestLine = lines.first().trimmed();
            QList<QByteArray> parts = requestLine.split(' ');
            QByteArray method = parts.size() > 0 ? parts[0] : QByteArray();
            QByteArray rawPath = parts.size() > 1 ? parts[1] : QByteArray();
            int qIdx = rawPath.indexOf('?');
            QByteArray path = qIdx >= 0 ? rawPath.left(qIdx) : rawPath;

            int contentLength = 0;
            for (int i = 1; i < lines.size(); ++i) {
                QByteArray line = lines[i].trimmed();
                if (line.toLower().startsWith("content-length:")) {
                    contentLength = line.mid(15).trimmed().toInt();
                }
            }

            if (buf.size() < hdrEnd + 4 + contentLength) {
                return;
            }

            QByteArray body = buf.mid(hdrEnd + 4, contentLength);
            buf.remove(0, hdrEnd + 4 + contentLength);

            if (method == "GET" && path == "/state") {
                QByteArray json = "{\"ok\":true,\"type\":\"text\",\"text\":\"\"}";
                writeHttp(socket, 200, "application/json", json, false);
            } else if (method == "GET" && path == "/events") {
                socket->write("HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nCache-Control: no-cache\r\nConnection: keep-alive\r\n\r\n");
                socket->flush();
                sseClients_.append(socket);
                return;
            } else if (method == "POST" && path == "/clipboard") {
                clipboardPostCount_.fetch_add(1);
                if (body.contains("\"type\":\"image\"")) {
                    imagePostCount_.fetch_add(1);
                } else {
                    textPostCount_.fetch_add(1);
                }
                writeHttp(socket, 200, "application/json", "{\"ok\":true,\"status\":\"applied\"}", false);
            } else {
                writeHttp(socket, 404, "application/json", "{\"ok\":false}", false);
            }
        }
    }

    void writeHttp(QTcpSocket* socket, int status, const QByteArray& contentType, const QByteArray& body, bool closeAfter) {
        QByteArray resp = "HTTP/1.1 " + QByteArray::number(status) + " OK\r\n"
            + "Content-Type: " + contentType + "\r\n"
            + "Content-Length: " + QByteArray::number(body.size()) + "\r\n"
            + (closeAfter ? "Connection: close\r\n" : "Connection: keep-alive\r\n")
            + "\r\n" + body;
        socket->write(resp);
        socket->flush();
        if (closeAfter) {
            socket->disconnectFromHost();
        }
    }

    QTcpServer server_;
    QList<QTcpSocket*> allSockets_;
    QList<QTcpSocket*> sseClients_;
    std::atomic<int> clipboardPostCount_{0};
    std::atomic<int> imagePostCount_{0};
    std::atomic<int> textPostCount_{0};
};

}

class TestImageEcho : public QObject {
    Q_OBJECT

private slots:
    void pixelFingerprintMatchesAcrossPngAndJpegReencode() {
        QByteArray png = makeTestPng(128, 96, QColor(24, 48, 96), QColor(200, 80, 40), true);
        QByteArray jpg = reencodeAsJpeg(png, 80);
        QByteArray differentPng = makeTestPng(128, 96, QColor(220, 30, 30), QColor(20, 200, 180), false);

        ImageFingerprint fpPng = ImageFingerprint::fromBytes(png, ImageFingerprint::computeRawHash(png));
        ImageFingerprint fpJpg = ImageFingerprint::fromBytes(jpg, ImageFingerprint::computeRawHash(jpg));
        ImageFingerprint fpDiff = ImageFingerprint::fromBytes(differentPng, ImageFingerprint::computeRawHash(differentPng));

        QVERIFY(fpPng.isValid());
        QVERIFY(fpJpg.isValid());
        QVERIFY(fpDiff.isValid());
        QVERIFY(fpPng.matches(fpJpg));
        QVERIFY(!fpPng.matches(fpDiff));
    }

    void controllerSuppressesSseEchoAndReencodedClipboardEcho() {
        FakePortalServer server;
        QVERIFY(server.start());

        WebClipController ctrl;
        ctrl.setHost(QStringLiteral("127.0.0.1"));
        ctrl.setPort(server.port());
        ctrl.setUseHttps(false);
        ctrl.setAutoSync(true);
        ctrl.connectToPortal();

        QTRY_VERIFY_WITH_TIMEOUT(ctrl.connected() && server.hasSseClient(), 4000);
        if (ctrl.pollTimer_) {
            ctrl.pollTimer_->stop();
        }
        QTest::qWait(100);
        server.resetCounts();
        const int baseRows = ctrl.clipModel()->rowCount();

        QByteArray remotePng = makeTestPng(120, 90, QColor(15, 75, 135), QColor(240, 120, 30));
        server.broadcastImageSse(remotePng, QStringLiteral("image/png"), QStringLiteral("phone-img-1"));

        QTRY_VERIFY_WITH_TIMEOUT(ctrl.clipModel()->rowCount() >= baseRows + 1, 3000);
        QTest::qWait(300);
        QCOMPARE(server.imagePostCount(), 0);

        QByteArray reencodedJpg = reencodeAsJpeg(remotePng, 80);
        ClipboardImage nativeReencoded;
        nativeReencoded.data.assign(
            reinterpret_cast<const uint8_t*>(reencodedJpg.constData()),
            reinterpret_cast<const uint8_t*>(reencodedJpg.constData()) + reencodedJpg.size());
        nativeReencoded.mime_type = "image/jpeg";
        nativeReencoded.valid = true;

        ctrl.handleNativeImage(nativeReencoded);
        QTest::qWait(250);
        QCOMPARE(server.imagePostCount(), 0);

        server.broadcastImageSse(reencodedJpg, QStringLiteral("image/jpeg"), QStringLiteral("phone-img-2-echo"));
        QTest::qWait(300);
        QCOMPARE(ctrl.clipModel()->rowCount(), baseRows + 1);
        QCOMPARE(server.imagePostCount(), 0);

        QByteArray newPng = makeTestPng(120, 90, QColor(10, 180, 60), QColor(40, 20, 200));
        ClipboardImage newNative;
        newNative.data.assign(
            reinterpret_cast<const uint8_t*>(newPng.constData()),
            reinterpret_cast<const uint8_t*>(newPng.constData()) + newPng.size());
        newNative.mime_type = "image/png";
        newNative.valid = true;
        ctrl.handleNativeImage(newNative);

        QTRY_COMPARE_WITH_TIMEOUT(server.imagePostCount(), 1, 3000);

        ctrl.disconnectFromPortal();
        server.stop();
    }

    void loopBreakerTripsAfterThreeRepeatedPushesAndTextEchoUnaffected() {
        FakePortalServer server;
        QVERIFY(server.start());

        WebClipController ctrl;
        ctrl.setHost(QStringLiteral("127.0.0.1"));
        ctrl.setPort(server.port());
        ctrl.setUseHttps(false);
        ctrl.setAutoSync(true);
        ctrl.connectToPortal();

        QTRY_VERIFY_WITH_TIMEOUT(ctrl.connected() && server.hasSseClient(), 4000);
        if (ctrl.pollTimer_) {
            ctrl.pollTimer_->stop();
        }
        server.resetCounts();
        const int baseRows = ctrl.clipModel()->rowCount();

        QSignalSpy toastSpy(&ctrl, &WebClipController::showToast);
        QByteArray img = makeTestPng(96, 96, QColor(30, 90, 150), QColor(230, 70, 50));
        QByteArray imgJpg = reencodeAsJpeg(img, 85);

        QVERIFY(ctrl.pushImageBytes(img, QStringLiteral("image/png")));
        QVERIFY(ctrl.pushImageBytes(imgJpg, QStringLiteral("image/jpeg")));
        QVERIFY(ctrl.pushImageBytes(img, QStringLiteral("image/png")));
        QVERIFY(!ctrl.pushImageBytes(imgJpg, QStringLiteral("image/jpeg")));

        QTRY_COMPARE_WITH_TIMEOUT(server.imagePostCount(), 3, 3000);

        bool sawLoopToast = false;
        for (const QList<QVariant>& args : toastSpy) {
            if (args.size() >= 2 && args[0].toString().contains(QStringLiteral("loop"), Qt::CaseInsensitive) && args[1].toBool()) {
                sawLoopToast = true;
                break;
            }
        }
        QVERIFY(sawLoopToast);

        server.broadcastTextSse(QStringLiteral("hello from phone"), QStringLiteral("phone-txt-1"));
        QTRY_VERIFY_WITH_TIMEOUT(ctrl.clipModel()->rowCount() >= baseRows + 4, 3000);
        QTest::qWait(300);
        QCOMPARE(server.textPostCount(), 0);

        ctrl.disconnectFromPortal();
        server.stop();
    }
};

QTEST_MAIN(TestImageEcho)
#include "test_image_echo.moc"
