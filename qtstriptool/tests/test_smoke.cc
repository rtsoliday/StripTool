#include "core/application.h"
#include "core/command_line.h"
#include "core/config.h"
#include "core/model.h"
#include "core/sample_buffer.h"
#include "services/acquisition_manager.h"
#include "services/channel_access.h"
#include "services/cpu_usage_provider.h"
#include "services/export_service.h"
#include "services/file_workflow.h"
#include "services/history_provider.h"
#include "services/runtime_capabilities.h"
#include "ui/about_banner.h"
#include "ui/controls_window.h"
#include "ui/help.h"
#include "ui/history_dialog.h"
#include "ui/main_window.h"
#include "ui/plot_widget.h"
#include "ui/pv_drop.h"
#include <QAction>
#include <QApplication>
#include <QCheckBox>
#include <QComboBox>
#include <QContextMenuEvent>
#include <QDoubleSpinBox>
#include <QDialog>
#include <QDragEnterEvent>
#include <QMimeData>
#include <QProcess>
#include <QDateTimeEdit>
#include <QIcon>
#include <QFileInfo>
#include <QFile>
#include <QImage>
#include <QInputDialog>
#include <QElapsedTimer>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QLocale>
#include <QMenu>
#include <QMessageBox>
#include <QMouseEvent>
#include <QPushButton>
#include <QPrintPreviewDialog>
#include <QPrintPreviewWidget>
#include <QRegularExpression>
#include <QSignalSpy>
#include <QScreen>
#include <QScrollBar>
#include <QSpinBox>
#include <QSettings>
#include <QScopeGuard>
#include <QStyle>
#include <QTabWidget>
#include <QTextBrowser>
#include <QtMath>
#include <QTimer>
#include <QTimeZone>
#include <QTemporaryDir>
#include <QUrlQuery>
#include <QTest>
#include <QTcpServer>
#include <QTcpSocket>
#include <QToolButton>
#include <clocale>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <sstream>
#include <thread>
#include <type_traits>
#ifdef STRIPTOOL_HAVE_SDDS
#include <SDDS.h>
#include <cstdlib>
#endif

namespace striptool {
// Inject protocol callbacks without a network server; production ingress and
// GUI delivery still run through the actual provider.
struct ChannelAccessProviderTestAccess {
  static void sample(ChannelAccessProvider& p, ChannelId id, double value) {
    p.queueSample(id, {std::chrono::system_clock::now(), value, 0, 0});
  }
  static void connection(ChannelAccessProvider& p, ChannelId id, ConnectionState state) {
    p.queueConnection(id, state, QStringLiteral("test"));
  }
  static void metadata(ChannelAccessProvider& p, ChannelId id, ChannelMetadata metadata) {
    p.queueMetadata(id, std::move(metadata));
  }
  // Delivers a DBR_CTRL_DOUBLE reply through the real CA callback.
  static void control(ChannelAccessProvider& p, ChannelId id, const dbr_ctrl_double& value) {
    event_handler_args args{};
    args.usr = p.active_.value(id);
    args.type = DBR_CTRL_DOUBLE;
    args.count = 1;
    args.status = ECA_NORMAL;
    args.dbr = &value;
    ChannelAccessProvider::controlCallback(args);
  }
  // Delivers a DBR_STRING DESC reply through the real CA callback.
  static void description(ChannelAccessProvider& p, ChannelId id, const char* value) {
    event_handler_args args{};
    args.usr = p.active_.value(id);
    args.type = DBR_STRING;
    args.count = 1;
    args.status = ECA_NORMAL;
    args.dbr = value;
    ChannelAccessProvider::descriptionCallback(args);
  }
};
}

namespace {
class HistoryHttpServer final : public QTcpServer {
public:
  std::function<void(QTcpSocket*)> respond;
  HistoryHttpServer() {
    listen(QHostAddress::LocalHost);
    connect(this, &QTcpServer::newConnection, this, [this] {
      while (hasPendingConnections()) {
        auto* socket = nextPendingConnection();
        auto received = std::make_shared<QByteArray>();
        auto sent = std::make_shared<bool>(false);
        connect(socket, &QTcpSocket::readyRead, socket, [this, socket, received, sent] {
          *received += socket->readAll();
          if (!*sent && received->contains("\r\n\r\n")) {
            *sent = true;
            if (respond) respond(socket);
          }
        });
        connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
      }
    });
  }
  QString root() const { return QStringLiteral("http://127.0.0.1:%1").arg(serverPort()); }
  static void send(QTcpSocket* socket, const QByteArray& body, bool length = true, bool close = true) {
    QByteArray headers = "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nConnection: close\r\n";
    if (length) headers += "Content-Length: " + QByteArray::number(body.size()) + "\r\n";
    socket->write(headers + "\r\n" + body);
    socket->flush();
    if (close) socket->disconnectFromHost();
  }
};
std::filesystem::path fixture(const char* name) {
  return std::filesystem::path("../tests/fixtures/config") / name;
}

// Switches LC_NUMERIC to an installed comma-decimal locale; callers restore
// "C". Returns false when no such locale is installed.
bool useCommaNumericLocale() {
  for (const char* name : {"de_DE.UTF-8", "de_DE.utf8"}) {
    if (std::setlocale(LC_NUMERIC, name) && std::localeconv()->decimal_point[0] == ',')
      return true;
  }
  return false;
}

void moveWhileDragging(QWidget* widget, const QPoint& position,
                       Qt::MouseButton heldButton) {
#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
  QMouseEvent move(QEvent::MouseMove, QPointF(position),
                   QPointF(widget->mapToGlobal(position)), Qt::NoButton,
                   heldButton, Qt::NoModifier);
#else
  QMouseEvent move(QEvent::MouseMove, QPointF(position), Qt::NoButton,
                   heldButton, Qt::NoModifier);
#endif
  QApplication::sendEvent(widget, &move);
}

class FakeChannelProvider final : public striptool::ChannelProvider {
public:
  using ChannelProvider::ChannelProvider;
  striptool::ChannelId connectChannel(const QString& name) override {
    names.insert(nextId, name);
    return nextId++;
  }
  void disconnectChannel(striptool::ChannelId id) override {
    names.remove(id);
    emit connectionChanged(id, striptool::ConnectionState::Disconnected,
                           QStringLiteral("Disconnected"));
  }
  void publishConnection(striptool::ChannelId id, striptool::ConnectionState state) {
    emit connectionChanged(id, state, QStringLiteral("test"));
  }
  void publishMetadata(striptool::ChannelId id,
                       const striptool::ChannelMetadata& metadata) {
    emit metadataChanged(id, metadata);
  }
  void publishDescription(striptool::ChannelId id, const QString& description) {
    emit descriptionReceived(id, description);
  }
  void publishSample(striptool::ChannelId id, const striptool::Sample& sample) {
    emit sampleReceived(id, sample);
  }
  QHash<striptool::ChannelId, QString> names;
private:
  striptool::ChannelId nextId = 1;
};

class RecordingHistoryProvider final : public striptool::HistoryProvider {
public:
  using HistoryProvider::HistoryProvider;
  striptool::HistoryRequestId request(const QString& channel,
                                      striptool::TimeRange range) override {
    const auto id = nextId++;
    requests.push_back({id, channel, range});
    return id;
  }
  void cancel(striptool::HistoryRequestId id) override { cancelled.push_back(id); }
  void succeed(striptool::HistoryRequestId id, const QString& channel,
               std::vector<striptool::Sample> samples) {
    emit resultReady(id, channel, std::move(samples));
  }
  void fail(striptool::HistoryRequestId id) {
    emit requestFailed(id, QStringLiteral("deliberate test failure"));
  }
  struct Request {
    striptool::HistoryRequestId id;
    QString channel;
    striptool::TimeRange range;
  };
  std::vector<Request> requests;
  std::vector<striptool::HistoryRequestId> cancelled;
private:
  striptool::HistoryRequestId nextId = 1;
};
}

class SmokeTests final : public QObject {
  Q_OBJECT
private slots:
  void queuedReconnectKeepsGapBeforeNewReading() {
    using Access = striptool::ChannelAccessProviderTestAccess;
    using striptool::ConnectionState;
    striptool::ChannelAccessProvider provider;
    striptool::AcquisitionManager acquisition(&provider);
    const auto id = acquisition.addChannel(QStringLiteral("QTST:QUEUED:RECONNECT"));
    // Deliver the whole outage in one GUI event, after the new reading.
    Access::connection(provider, id, ConnectionState::Connected);
    Access::sample(provider, id, 1);
    Access::connection(provider, id, ConnectionState::Disconnected);
    Access::connection(provider, id, ConnectionState::Connected);
    Access::sample(provider, id, 2);
    const auto beforeDrain = std::chrono::system_clock::now();
    QTest::qSleep(2);
    QTRY_COMPARE(acquisition.buffer(id)->size(), std::size_t{3});
    const auto samples = acquisition.buffer(id)->samples();
    QVERIFY(!samples[1].plotable);
    QVERIFY(samples[1].timestamp <= beforeDrain);
    QVERIFY(samples[0].timestamp <= samples[1].timestamp);
    QVERIFY(samples[1].timestamp <= samples[2].timestamp);
    QCOMPARE(samples[2].value, 2.0);
  }
  void overflowDoesNotReplayPreDisconnectValue() {
    using Access = striptool::ChannelAccessProviderTestAccess;
    using striptool::ConnectionState;
    striptool::ChannelAccessProvider provider;
    striptool::AcquisitionManager acquisition(&provider);
    const auto id = acquisition.addChannel(QStringLiteral("QTST:OVERFLOW:RECONNECT"));
    Access::connection(provider, id, ConnectionState::Connected);
    for (std::size_t i = 0; i <= provider.kMaximumPendingUpdates; ++i)
      Access::sample(provider, id, double(i));
    Access::connection(provider, id, ConnectionState::Disconnected);
    Access::connection(provider, id, ConnectionState::Connected);
    QTRY_VERIFY(!acquisition.buffer(id)->empty());
    QVERIFY(!acquisition.buffer(id)->latest()->plotable);
    Access::sample(provider, id, 42);
    QTRY_VERIFY(acquisition.buffer(id)->latest()->plotable);
    QCOMPARE(acquisition.buffer(id)->latest()->value, 42.0);
  }
  void caInboxPreservesOrderedSamples() {
    striptool::ChannelAccessProvider provider;
    striptool::AcquisitionManager acquisition(&provider);
    const auto id = acquisition.addChannel(QStringLiteral("QTST:MEMORY:ORDER"), 2000);
    using Access = striptool::ChannelAccessProviderTestAccess;
    Access::connection(provider, id, striptool::ConnectionState::Connected);
    QTRY_COMPARE(acquisition.metadata(id).connection, striptool::ConnectionState::Connected);
    std::thread producer([&] {
      for (int i = 0; i < 1000; ++i) Access::sample(provider, id, i == 500 ? 10000 : i);
    });
    producer.join();
    QVERIFY(provider.pendingUpdateCount() <= provider.kMaximumPendingUpdates);
    QVERIFY(provider.pendingUpdateBytes() <= provider.kMaximumPendingBytes);
    QTRY_COMPARE(acquisition.buffer(id)->size(), std::size_t(1000));
    const auto samples = acquisition.buffer(id)->samples();
    for (int i = 0; i < 1000; ++i) QCOMPARE(samples[i].value, double(i == 500 ? 10000 : i));
    QCOMPARE(provider.pendingUpdateBytes(), std::size_t(0));
  }
  void caInboxOverflow_data() {
    QTest::addColumn<bool>("disconnected");
    QTest::newRow("connected") << false;
    QTest::newRow("disconnected") << true;
  }
  void caInboxOverflow() {
    QFETCH(bool, disconnected);
    striptool::ChannelAccessProvider provider;
    striptool::AcquisitionManager acquisition(&provider);
    const auto id = acquisition.addChannel(QStringLiteral("QTST:MEMORY:OVERFLOW"), 100);
    using Access = striptool::ChannelAccessProviderTestAccess;
    Access::connection(provider, id, striptool::ConnectionState::Connected);
    QTRY_COMPARE(acquisition.metadata(id).connection, striptool::ConnectionState::Connected);
    QSignalSpy lost(&provider, &striptool::ChannelProvider::dataLoss);
    const int count = int(provider.kMaximumPendingUpdates) * 2;
    std::thread producer([&] {
      for (int i = 0; i < count; ++i) Access::sample(provider, id, i);
      if (disconnected) Access::connection(provider, id, striptool::ConnectionState::Disconnected);
      striptool::ChannelMetadata metadata;
      metadata.connection = striptool::ConnectionState::Connected; // A stale CTRL response.
      Access::metadata(provider, id, metadata);
    });
    producer.join();
    QVERIFY(provider.pendingUpdateCount() <= provider.kMaximumPendingUpdates);
    QVERIFY(provider.pendingUpdateBytes() <= provider.kMaximumPendingBytes);
    QTRY_COMPARE(lost.count(), 1);
    const auto samples = acquisition.buffer(id)->samples();
    QVERIFY(!samples.empty());
    QVERIFY(!samples.front().plotable);
    QCOMPARE(acquisition.metadata(id).connection, disconnected ? striptool::ConnectionState::Disconnected
                                                             : striptool::ConnectionState::Connected);
    if (disconnected) QVERIFY(!samples.back().plotable);
    else { QVERIFY(samples.back().plotable); QCOMPARE(samples.back().value, double(count - 1)); }
    Access::sample(provider, id, 99);
    QTRY_COMPARE(acquisition.buffer(id)->latest()->value, 99.0);
  }
  void caInboxByteLimitAndRetirement() {
    striptool::ChannelAccessProvider provider;
    striptool::AcquisitionManager acquisition(&provider);
    const auto id = acquisition.addChannel(QStringLiteral("QTST:MEMORY:BYTES"));
    QCoreApplication::processEvents();
    QSignalSpy lost(&provider, &striptool::ChannelProvider::dataLoss);
    for (int i = 0; i < 3000; ++i) {
      striptool::ChannelMetadata metadata;
      metadata.description.assign(1024, 'x');
      striptool::ChannelAccessProviderTestAccess::metadata(provider, id, std::move(metadata));
    }
    QVERIFY(provider.pendingUpdateBytes() <= provider.kMaximumPendingBytes);
    QTRY_COMPARE(lost.count(), 1);
    connect(&provider, &striptool::ChannelProvider::dataLoss, &acquisition,
            [&](striptool::ChannelId channel, const QString&) { acquisition.removeChannel(channel); });
    for (std::size_t i = 0; i <= provider.kMaximumPendingUpdates; ++i)
      striptool::ChannelAccessProviderTestAccess::sample(provider, id, double(i));
    QTRY_COMPARE(provider.retainedStateCount(), std::size_t(0));
    QCOMPARE(provider.pendingUpdateBytes(), std::size_t(0));
    for (int i = 0; i < 200; ++i) {
      const auto channel = provider.connectChannel(QStringLiteral("QTST:MEMORY:RETIRED"));
      QCOMPARE(provider.retainedStateCount(), std::size_t(1));
      provider.disconnectChannel(channel);
      QCOMPARE(provider.retainedStateCount(), std::size_t(0));
    }
    QCOMPARE(provider.pendingUpdateCount(), std::size_t(0));
  }
  void sampleStorageShrinksAndReleases() {
    striptool::SampleBuffer buffer(10000);
    const auto start = std::chrono::system_clock::time_point{};
    for (int i = 0; i < 12000; ++i) buffer.append({start + std::chrono::seconds(i), double(i)});
    buffer.setCapacity(3);
    QCOMPARE(buffer.size(), std::size_t(3));
    QCOMPARE(buffer.samples().front().value, 11997.0);
    QCOMPARE(buffer.latest()->value, 11999.0);
    QVERIFY(buffer.reservedBytes() <= 3 * sizeof(striptool::Sample));
    buffer.clear();
    QCOMPARE(buffer.reservedBytes(), std::size_t(0));
    for (int i = 0; i < 8; ++i) buffer.append({start, double(i)});
    QCOMPARE(buffer.size(), std::size_t(3));
    QCOMPARE(buffer.latest()->value, 7.0);
    QVERIFY(buffer.reservedBytes() <= 3 * sizeof(striptool::Sample));
  }
  void boundedArchiveHistoryAndStorageRelease() {
    striptool::MainWindow window;
    auto* plot = window.plotWidget();
    auto* notice = window.findChild<QLabel*>(QStringLiteral("historyReductionNotice"));
    QVERIFY(notice && notice->isHidden());
    const auto maximum = plot->kMaximumHistorySamples;
    const auto start = std::chrono::system_clock::time_point{};
    std::vector<striptool::Sample> history;
    for (std::size_t i = 0; i < 4 * maximum; ++i)
      history.push_back({start + std::chrono::seconds(i), 0.0});
    history[maximum / 2].plotable = false;
    history[maximum].value = 10000;
    history[2 * maximum].value = -10000;
    plot->joinHistoricalSamples(0, history);
    QVERIFY(plot->historyReduced(0));
    QVERIFY(!notice->isHidden());
    const auto& retained = plot->curveSamples(0);
    QVERIFY(retained.size() <= maximum);
    QCOMPARE(retained.front().timestamp, history.front().timestamp);
    QCOMPARE(retained.back().timestamp, history.back().timestamp);
    QVERIFY(std::any_of(retained.begin(), retained.end(), [](const auto& s) { return s.value == 10000; }));
    QVERIFY(std::any_of(retained.begin(), retained.end(), [](const auto& s) { return s.value == -10000; }));
    QVERIFY(std::any_of(retained.begin(), retained.end(), [](const auto& s) { return !s.plotable; }));
    const auto copy = retained;
    for (int i = 0; i < 5; ++i) plot->joinHistoricalSamples(0, copy);
    QVERIFY(plot->retainedSampleBytes(0) <= 2 * maximum * sizeof(striptool::Sample));
    plot->clearCurveSamples(0);
    QCOMPARE(plot->retainedSampleBytes(0), std::size_t(0));
    QVERIFY(!plot->historyReduced(0));
    QVERIFY(notice->isHidden());
    plot->setCurveSamples(0, std::vector<striptool::Sample>(10000));
    plot->setCurveSamples(0, std::vector<striptool::Sample>(2));
    QVERIFY(plot->retainedSampleBytes(0) <= 4 * sizeof(striptool::Sample));
    plot->setCurveSamples(0, {});
    QCOMPARE(plot->retainedSampleBytes(0), std::size_t(0));
  }
  void archiveParserRejectsOversizedResponses() {
    QString error;
    QVERIFY(striptool::parseArchiverJson(
        QByteArray(int(striptool::kMaximumHistoryResponseBytes + 1), ' '), &error).empty());
    QVERIFY(error.contains("byte limit"));
    const QByteArray json = R"([{"data":[{"secs":1,"nanos":0,"val":1},{"secs":2,"nanos":0,"val":2},{}]}])";
    QVERIFY(striptool::parseArchiverJson(json, &error, 2).empty());
    QVERIFY(error.contains("sample limit"));
    QCOMPARE(striptool::parseArchiverJson(json, &error, 3).size(), std::size_t(2));
    QVERIFY(error.isEmpty());
  }
  void archiveDownloadByteLimit_data() {
    QTest::addColumn<bool>("contentLength");
    QTest::newRow("advertised-size") << true;
    QTest::newRow("streamed-size") << false;
  }
  void archiveDownloadByteLimit() {
    QFETCH(bool, contentLength);
    HistoryHttpServer server;
    QVERIFY(server.isListening());
    server.respond = [=](QTcpSocket* socket) {
      HistoryHttpServer::send(socket, QByteArray(4096, 'x'), contentLength);
    };
    striptool::ArchiverHistoryProvider provider(server.root());
    provider.maximumResponseBytes = 1024;
    QSignalSpy failed(&provider, &striptool::HistoryProvider::requestFailed);
    QSignalSpy ready(&provider, &striptool::HistoryProvider::resultReady);
    const auto now = std::chrono::system_clock::now();
    provider.request(QStringLiteral("test"), {now - std::chrono::hours(1), now});
    QTRY_COMPARE(failed.count(), 1);
    QVERIFY(failed[0][1].toString().contains("limit"));
    QCOMPARE(ready.count(), 0);
    QCOMPARE(provider.pendingRequestCount(), 0);
    QCOMPARE(provider.bufferedBytes(), qint64(0));
  }
  void archiveAggregateBudgetCancellationAndTimeout() {
    HistoryHttpServer server;
    QVERIFY(server.isListening());
    server.respond = [](QTcpSocket* socket) {
      HistoryHttpServer::send(socket, QByteArray(700, ' '), false, false);
    };
    striptool::ArchiverHistoryProvider provider(server.root());
    provider.maximumResponseBytes = 2048;
    provider.maximumBufferedBytes = 1000;
    provider.maximumRequests = 2;
    QSignalSpy failed(&provider, &striptool::HistoryProvider::requestFailed);
    QSignalSpy cancelled(&provider, &striptool::HistoryProvider::requestCancelled);
    const auto now = std::chrono::system_clock::now();
    const striptool::TimeRange range{now - std::chrono::hours(1), now};
    const auto a = provider.request(QStringLiteral("a"), range);
    const auto b = provider.request(QStringLiteral("b"), range);
    provider.request(QStringLiteral("c"), range);
    QTRY_COMPARE(failed.count(), 2); // Concurrent-request limit, then shared byte budget.
    QVERIFY(provider.bufferedBytes() <= provider.maximumBufferedBytes);
    QCOMPARE(provider.pendingRequestCount(), 1);
    provider.cancel(a); provider.cancel(b);
    QCOMPARE(cancelled.count(), 1);
    QCOMPARE(provider.bufferedBytes(), qint64(0));
    provider.requestTimeoutMs = 30;
    provider.request(QStringLiteral("timeout"), range);
    QTRY_COMPARE(failed.count(), 3);
    QVERIFY(failed.last()[1].toString().contains("timed out"));
    QCOMPARE(provider.pendingRequestCount(), 0);
    QCOMPARE(provider.bufferedBytes(), qint64(0));
  }
  void archiveWorkerParsingAndSampleLimit() {
    HistoryHttpServer server;
    QVERIFY(server.isListening());
    const QByteArray body = R"([{"data":[{"secs":1,"nanos":0,"val":1},{"secs":2,"nanos":0,"val":2}]}])";
    server.respond = [=](QTcpSocket* socket) { HistoryHttpServer::send(socket, body); };
    striptool::ArchiverHistoryProvider provider(server.root());
    QSignalSpy failed(&provider, &striptool::HistoryProvider::requestFailed);
    QSignalSpy ready(&provider, &striptool::HistoryProvider::resultReady);
    const auto now = std::chrono::system_clock::now();
    const striptool::TimeRange range{now - std::chrono::hours(1), now};
    provider.maximumSamples = 1;
    provider.request(QStringLiteral("sample-limit"), range);
    QTRY_COMPARE(failed.count(), 1);
    QVERIFY(failed[0][1].toString().contains("sample limit"));
    QCOMPARE(provider.bufferedBytes(), qint64(0));
    provider.maximumSamples = 10;
    provider.request(QStringLiteral("valid"), range);
    QTRY_COMPARE(ready.count(), 1);
    const auto samples = qvariant_cast<std::vector<striptool::Sample>>(ready[0][2]);
    QCOMPARE(samples.size(), std::size_t(2));
    QCOMPARE(samples.back().value, 2.0);
    QCOMPARE(provider.pendingRequestCount(), 0);
    QCOMPARE(provider.bufferedBytes(), qint64(0));
    auto closing = std::make_unique<striptool::ArchiverHistoryProvider>(server.root());
    bool delivered = false;
    connect(closing.get(), &striptool::HistoryProvider::resultReady, &server,
            [&] { delivered = true; closing.reset(); });
    closing->request(QStringLiteral("close-in-result-handler"), range);
    QTRY_VERIFY(delivered);
    QVERIFY(!closing);
  }
  void metadataIsConfigured() {
    QCOMPARE(QApplication::applicationName(), QStringLiteral("qtstriptool"));
    QCOMPARE(QApplication::organizationName(), QStringLiteral("EPICS"));
    QVERIFY(!striptool::qtVersion().isEmpty());
    QVERIFY(!striptool::epicsVersion().isEmpty());
    QVERIFY(striptool::versionText().contains(QStringLiteral("Qt StripTool")));
    QCOMPARE(QApplication::style()->objectName(), QStringLiteral("fusion"));
  }
  void applicationUsesCNumericLocale() {
    // Qt adopts the environment locale on Unix; configuration and EPICS
    // environment numbers always use '.' as the decimal point.
    const auto restoreLocale = qScopeGuard([] { std::setlocale(LC_NUMERIC, "C"); });
    if (!useCommaNumericLocale()) QSKIP("no comma-decimal locale is installed");
    striptool::configureApplication(*qApp);
    QCOMPARE(QByteArray(std::setlocale(LC_NUMERIC, nullptr)), QByteArray("C"));
    QCOMPARE(QApplication::applicationName(), QStringLiteral("qtstriptool"));
  }
  void testProcessKeepsChannelAccessAndArchiveLocal() {
    // main() overrides an operator shell, which points EPICS at a site gateway
    // and leaves the Archiver at the operational server: test PV names must
    // reach neither.
    QCOMPARE(qgetenv("EPICS_CA_AUTO_ADDR_LIST"), QByteArray("NO"));
    QCOMPARE(qgetenv("EPICS_CA_ADDR_LIST"), QByteArray("127.0.0.1"));
    QVERIFY(!qEnvironmentVariableIsSet("EPICS_CA_NAME_SERVERS"));
    QCOMPARE(qgetenv("EPICS_PVA_AUTO_ADDR_LIST"), QByteArray("NO"));
    QCOMPARE(qgetenv("EPICS_PVA_ADDR_LIST"), QByteArray("127.0.0.1"));
    QVERIFY(!qEnvironmentVariableIsSet("EPICS_PVA_NAME_SERVERS"));
    QVERIFY(striptool::ArchiverHistoryProvider::configuredRetrievalRoot() !=
            striptool::ArchiverHistoryProvider::defaultRetrievalRoot());
  }
  void mainWindowHasStableScaffold() {
    striptool::MainWindow window;
    QCOMPARE(window.objectName(), QStringLiteral("mainWindow"));
    QCOMPARE(window.windowTitle(), striptool::applicationName());
    QVERIFY(window.findChild<striptool::PlotWidget*>(QStringLiteral("plotArea")));
    QVERIFY(window.findChild<QAction*>(QStringLiteral("exitAction")));
    QVERIFY(window.findChild<QAction*>(QStringLiteral("aboutAction")));
    QVERIFY(window.findChild<QAction*>(QStringLiteral("pauseAction")));
    QVERIFY(window.findChild<QAction*>(QStringLiteral("autoScaleAction")));
    QVERIFY(window.findChild<QAction*>(QStringLiteral("resetAction")));
    QVERIFY(window.findChild<QAction*>(QStringLiteral("showControlsAction")));
    QVERIFY(window.findChild<QAction*>(QStringLiteral("graphOpenAction")));
    QVERIFY(window.findChild<QAction*>(QStringLiteral("graphSaveAction")));
    QVERIFY(window.findChild<QAction*>(QStringLiteral("exportTextAction")));
    QVERIFY(window.findChild<QAction*>(QStringLiteral("exportCsvAction")));
    QVERIFY(window.findChild<QAction*>(QStringLiteral("snapshotAction")));
    QVERIFY(window.findChild<QAction*>(QStringLiteral("printAction")));
    QVERIFY(window.findChild<QAction*>(QStringLiteral("printPreviewAction")));
    QVERIFY(window.findChild<QAction*>(QStringLiteral("historyAction")));
    QVERIFY(window.findChild<QAction*>(QStringLiteral("helpAction")));
    QVERIFY(!window.findChild<QAction*>(QStringLiteral("retryConnectionsAction")));
    auto* autoScale = window.findChild<QAction*>(QStringLiteral("autoScaleAction"));
    QVERIFY(autoScale->isCheckable());
    QVERIFY(autoScale->isChecked());
    QVERIFY(window.findChild<QAction*>(QStringLiteral("pauseAction"))->isCheckable());
    QVERIFY(window.findChild<QAction*>(QStringLiteral("graphOpenAction"))->isEnabled());
    QVERIFY(window.findChild<QAction*>(QStringLiteral("exportCsvAction"))->isEnabled());
    QVERIFY(window.controlsWindow());
  }
  void helpTopicsSearchAndWindowReuse() {
    striptool::MainWindow window;
    window.stopAcquisition();
    window.show();
    auto* helpAction = window.findChild<QAction*>(QStringLiteral("helpAction"));
    QVERIFY(helpAction->shortcuts().contains(QKeySequence(Qt::Key_F1)));
    helpAction->trigger();
    auto* help = window.findChild<QDialog*>(QStringLiteral("helpWindow"));
    QVERIFY(help);
    QVERIFY(help->isVisible());
    QVERIFY(!help->isModal());
    auto* topics = help->findChild<QListWidget*>(QStringLiteral("helpTopics"));
    auto* browser = help->findChild<QTextBrowser*>(QStringLiteral("helpBrowser"));
    auto* find = help->findChild<QLineEdit*>(QStringLiteral("helpFind"));
    auto* matches = help->findChild<QLabel*>(QStringLiteral("helpMatches"));
    auto* next = help->findChild<QToolButton*>(QStringLiteral("helpNext"));
    auto* previous = help->findChild<QToolButton*>(QStringLiteral("helpPrevious"));
    QVERIFY(topics && browser && find && matches && next && previous);
    QVERIFY(topics->count() >= 8);
    QVERIFY(browser->toPlainText().contains(QStringLiteral("QTSTRIPTOOL_ARCHIVER_URL")));
    QVERIFY(!next->isEnabled());
    const QString output = qEnvironmentVariable("QTSTRIPTOOL_VISUAL_OUTPUT");
    if (!output.isEmpty()) {
      QApplication::processEvents();
      const auto directory = std::filesystem::path(output.toStdString()).parent_path();
      QVERIFY(help->grab().save(QString::fromStdString((directory / "help-topics.png").string())));
    }
    // Search traverses the complete guide, rather than just the current topic.
    find->setText(QStringLiteral("ARCHIVER"));
    const auto selections = browser->extraSelections();
    QVERIFY(selections.size() > 2);
    QVERIFY(next->isEnabled());
    const auto initial = browser->textCursor().selectionStart();
    next->click();
    QVERIFY(browser->textCursor().selectionStart() != initial);
    previous->click();
    QCOMPARE(browser->textCursor().selectionStart(), initial);
    find->setFocus();
    QTest::keyClick(find, Qt::Key_Return);
    QVERIFY(help->isVisible());
    QVERIFY(browser->textCursor().selectionStart() != initial);
    QTest::keyClick(find, Qt::Key_Return, Qt::ShiftModifier);
    QCOMPARE(browser->textCursor().selectionStart(), initial);
    for (int i = 0; i < selections.size(); ++i) next->click();
    QCOMPARE(browser->textCursor().selectionStart(), initial);
    find->setText(QStringLiteral("archiver"));
    QCOMPARE(browser->extraSelections().size(), selections.size());
    find->setText(QStringLiteral("no-such-help-phrase-123456"));
    QCOMPARE(matches->text(), QStringLiteral("No matches"));
    QVERIFY(browser->extraSelections().isEmpty());
    QVERIFY(!browser->textCursor().hasSelection());
    QVERIFY(!previous->isEnabled());
    find->clear();
    QVERIFY(matches->text().isEmpty());

    window.findChild<QAction*>(QStringLiteral("keyboardShortcutsAction"))->trigger();
    QCOMPARE(window.findChild<QDialog*>(QStringLiteral("helpWindow")), help);
    QCOMPARE(topics->currentItem()->data(Qt::UserRole).toString(), QStringLiteral("keyboard-shortcuts"));
    // A list after a Markdown heading keeps only its lead-in bold.
    const auto mouseText = browser->document()->find(QStringLiteral("drag empty plot space"));
    QVERIFY(!mouseText.isNull());
    QVERIFY(mouseText.charFormat().fontWeight() < QFont::DemiBold);
    topics->setCurrentRow(2);
    QVERIFY(browser->verticalScrollBar()->value() > 0);
    browser->verticalScrollBar()->setValue(0);
    QCOMPARE(topics->currentRow(), 0);
    help->activateWindow();
    QTest::qWait(20);
    QTest::keyClick(browser, Qt::Key_F, Qt::ControlModifier);
    QTRY_VERIFY(find->hasFocus());
    find->setText(QStringLiteral("archiver"));
    const auto shortcutStart = browser->textCursor().position();
    QTest::keyClick(find, Qt::Key_F3);
    QVERIFY(browser->textCursor().position() != shortcutStart);
    QTest::keyClick(find, Qt::Key_F3, Qt::ShiftModifier);
    QCOMPARE(browser->textCursor().position(), shortcutStart);
    QTest::keyClick(find, Qt::Key_Escape);
    QVERIFY(!help->isVisible());
    helpAction->trigger();
    QCOMPARE(window.findChildren<QDialog*>(QStringLiteral("helpWindow")).size(), 1);
    QVERIFY(help->isVisible());
    help->close();

    // The Controls window has the same menu and opens its relevant topic.
    auto* controls = window.controlsWindow();
    controls->findChild<QAction*>(QStringLiteral("controlsHelpAction"))->trigger();
    auto* controlHelp = controls->findChild<QDialog*>(QStringLiteral("helpWindow"));
    QVERIFY(controlHelp && controlHelp->isVisible());
    QCOMPARE(controlHelp->findChild<QListWidget*>(QStringLiteral("helpTopics"))
                 ->currentItem()->data(Qt::UserRole).toString(), QStringLiteral("configure-curves"));
    QVERIFY(controls->findChild<QAction*>(QStringLiteral("controlsKeyboardShortcutsAction")));
    QVERIFY(controls->findChild<QAction*>(QStringLiteral("controlsOnlineManualAction")));
    controlHelp->findChild<QPushButton*>(QStringLiteral("helpClose"))->click();
    QVERIFY(!controlHelp->isVisible());
  }
  void aboutDialogCreditsAndHelpHandoff() {
    striptool::MainWindow window;
    window.stopAcquisition();
    for (QWidget* owner : {static_cast<QWidget*>(&window),
                           static_cast<QWidget*>(window.controlsWindow())}) {
      QString credits, footer, title;
      bool bannerAnimating = false;
      bool lastCreditVisible = false;
      bool creditsFitWithoutGap = false;
      bool imageSaved = true;
      const QString output = qEnvironmentVariable("QTSTRIPTOOL_VISUAL_OUTPUT");
      QTimer::singleShot(0, owner, [&] {
        auto* dialog = owner->findChild<QDialog*>(QStringLiteral("aboutDialog"));
        if (!dialog) return;
        if (auto* browser = dialog->findChild<QTextBrowser*>(QStringLiteral("aboutCredits")))
          credits = browser->toPlainText();
        if (auto* label = dialog->findChild<QLabel*>(QStringLiteral("aboutFooter"))) footer = label->text();
        if (auto* label = dialog->findChild<QLabel*>(QStringLiteral("aboutTitle"))) title = label->text();
        if (auto* timer = dialog->findChild<QTimer*>(QStringLiteral("aboutAnimationTimer")))
          bannerAnimating = timer->isActive();
        if (!output.isEmpty()) {
          const auto directory = std::filesystem::path(output.toStdString()).parent_path();
          imageSaved = dialog->grab().save(QString::fromStdString((directory / "about.png").string()));
        }
        if (auto* browser = dialog->findChild<QTextBrowser*>(QStringLiteral("aboutCredits"))) {
          // The dialog is sized to its credits, not left with a large blank area.
          creditsFitWithoutGap = browser->viewport()->height()
              <= qCeil(browser->document()->size().height()) + 40;
          const auto last = browser->document()->find(QStringLiteral("Vladimir Romano"));
          browser->setTextCursor(last);
          browser->ensureCursorVisible();
          lastCreditVisible = !last.isNull()
              && browser->cursorRect(last).top() >= 0
              && browser->cursorRect(last).bottom() <= browser->viewport()->height();
        }
        if (auto* open = dialog->findChild<QPushButton*>(QStringLiteral("aboutOpenHelp"))) open->click();
        else dialog->reject();
      });
      const QString action = owner == &window ? QStringLiteral("aboutAction")
          : QStringLiteral("controlsAboutAction");
      owner->findChild<QAction*>(action)->trigger();
      QCOMPARE(title, striptool::applicationName());
      for (const auto& name : {"Robert Soliday", "Janet Anderson", "Christopher A. Larrieu",
                               "Albert Kagarmanov", "Kenneth Evans", "Deb Kirstens", "Vladimir Romano"})
        QVERIFY(credits.contains(QLatin1String(name)));
      QVERIFY(footer.contains(striptool::qtVersion()));
      QVERIFY(footer.contains(striptool::epicsVersion()));
      QVERIFY(bannerAnimating);
      QVERIFY(lastCreditVisible);
      QVERIFY(creditsFitWithoutGap);
      QVERIFY(imageSaved);
      auto* help = owner->findChild<QDialog*>(QStringLiteral("helpWindow"));
      QVERIFY(help && help->isVisible());
      QVERIFY(!QApplication::activeModalWidget());
      help->close();
    }
  }
  void aboutBannerClickScrollsMessage() {
    striptool::AboutBanner banner;
    banner.resize(banner.sizeHint());
    banner.show();
    QVERIFY(banner.message().isEmpty());
    QTest::mouseClick(&banner, Qt::LeftButton);
    const QString first = banner.message();
    QCOMPARE(first, QStringLiteral("Happy trending!"));
    // Clicking again does not interrupt a message that is still scrolling.
    QTest::mouseClick(&banner, Qt::LeftButton);
    QCOMPARE(banner.message(), first);
    QTest::qWait(900);
    const QImage image = banner.grab().toImage();
    QVERIFY(!image.isNull());
    const QString output = qEnvironmentVariable("QTSTRIPTOOL_VISUAL_OUTPUT");
    if (!output.isEmpty()) {
      const auto directory = std::filesystem::path(output.toStdString()).parent_path();
      QVERIFY(image.save(QString::fromStdString((directory / "about-banner-message.png").string())));
    }
    QCOMPARE(banner.message(), first);
    // Hiding ends the message; the next click shows the next one.
    banner.hide();
    QVERIFY(banner.message().isEmpty());
    banner.show();
    QTest::mouseClick(&banner, Qt::LeftButton);
    QVERIFY(!banner.message().isEmpty());
    QVERIFY(banner.message() != first);
  }
  void helpManualUsesSiteOverride() {
    const bool wasSet = qEnvironmentVariableIsSet("STRIP_HELP_PATH");
    const QByteArray original = qgetenv("STRIP_HELP_PATH");
    const auto restore = qScopeGuard([&] {
      if (wasSet) qputenv("STRIP_HELP_PATH", original);
      else qunsetenv("STRIP_HELP_PATH");
    });
    qunsetenv("STRIP_HELP_PATH");
    QCOMPARE(striptool::helpManualUrl(), QUrl(QStringLiteral("https://ops.aps.anl.gov/manuals/QtStripTool/")));
    qputenv("STRIP_HELP_PATH", "https://example.org/site-guide#curves");
    QCOMPARE(striptool::helpManualUrl(), QUrl(QStringLiteral("https://example.org/site-guide#curves")));
    qputenv("STRIP_HELP_PATH", "site help/index.html");
    QCOMPARE(striptool::helpManualUrl(), QUrl::fromLocalFile(QFileInfo(QStringLiteral("site help/index.html")).absoluteFilePath()));
    qputenv("STRIP_HELP_PATH", "");
    QVERIFY(striptool::helpManualUrl().scheme() == QStringLiteral("https"));
  }
  void pvDropsAddCurvesOnBothScreens() {
    striptool::MainWindow window;
    window.stopAcquisition();
    window.show();
    window.showControls();
    auto* controls = window.controlsWindow();
    auto* pendingName = controls->findChild<QLineEdit*>(QStringLiteral("curveName5"));
    pendingName->setText(QStringLiteral("pending:edit"));
    auto drop = [](QWidget* target, const QString& text) {
      QMimeData mime;
      mime.setText(text);
      QDragEnterEvent enter(QPoint(10, 10), Qt::CopyAction, &mime,
                            Qt::MiddleButton, Qt::NoModifier);
      QApplication::sendEvent(target, &enter);
      if (!enter.isAccepted()) return false;
      // Model an external source that releases its selection at mouse-up.
      mime.clear();
      QDropEvent event(QPointF(10, 10), Qt::CopyAction, &mime,
                       Qt::MiddleButton, Qt::NoModifier);
      QApplication::sendEvent(target, &event);
      return event.isAccepted() && event.dropAction() == Qt::CopyAction;
    };
    // Drop over a line editor must add curves instead of inserting PV text.
    QVERIFY(drop(pendingName, QStringLiteral("test:first test:second test:first")));
    QCOMPARE(window.model().curves[0].name, std::string("test:first"));
    QCOMPARE(window.model().curves[1].name, std::string("test:second"));
    QVERIFY(!window.model().curves[2].nameSet);
    QCOMPARE(pendingName->text(), QStringLiteral("pending:edit"));
    QVERIFY(drop(window.plotWidget(), QStringLiteral("test:third\ntest:fourth")));
    QCOMPARE(window.plotWidget()->model().curves[2].name, std::string("test:third"));
    QVERIFY(window.plotWidget()->model().curves[2].plotted);
    QVERIFY(drop(controls, QStringLiteral("test:third")));
    QVERIFY(!window.model().curves[4].nameSet);
    QVERIFY(!drop(controls, QString(64, QLatin1Char('x'))));
    QVERIFY(!drop(controls, QStringLiteral("invalid") + QChar(0)));
    window.stopAcquisition();
  }
  void pvDropCapacityIsTransactionalAndReplotsExistingCurves() {
    auto model = striptool::makeDefaultModel();
    striptool::ControlsWindow controls(&model);
    QSignalSpy acquisition(&controls,
                            &striptool::ControlsWindow::acquisitionConfigurationChanged);
    QStringList names;
    for (int i = 0; i < 9; ++i) names.append(QStringLiteral("test:%1").arg(i));
    QVERIFY(controls.addPvs(names));
    QCOMPARE(acquisition.count(), 1);
    QVERIFY(!controls.addPvs({QStringLiteral("test:9"), QStringLiteral("test:10")}));
    QVERIFY(!model.curves[9].nameSet);
    QCOMPARE(acquisition.count(), 1);
    model.curves[0].plotted = false;
    QVERIFY(controls.addPvs({QStringLiteral("test:0")}));
    QVERIFY(model.curves[0].plotted);
    QCOMPARE(acquisition.count(), 1);
    QVERIFY(controls.addPvs({QStringLiteral("test:9")}));
    QVERIFY(!controls.addPvs({QStringLiteral("test:10")}));
    QCOMPARE(model.curves[9].name, std::string("test:9"));
  }
  void invalidPvEntryIsRejectedAndKept() {
    // The PV field accepts the names a drop accepts. A rejected entry is
    // reported and kept for correction instead of being truncated to the
    // row editor's length or written into a curve row.
    auto model = striptool::makeDefaultModel();
    striptool::ControlsWindow controls(&model);
    QSignalSpy changed(&controls, &striptool::ControlsWindow::modelChanged);
    QSignalSpy acquisition(&controls,
                           &striptool::ControlsWindow::acquisitionConfigurationChanged);
    auto* entry = controls.findChild<QLineEdit*>(QStringLiteral("pvEntry"));
    auto* row = controls.findChild<QLineEdit*>(QStringLiteral("curveName0"));
    auto* connect = controls.findChild<QPushButton*>(QStringLiteral("connectButton"));
    QString warning;
    const auto connectEntry = [&](const QString& text) {
      warning.clear();
      entry->setText(text);
      QTimer::singleShot(0, &controls, [&warning] {
        if (auto* box = qobject_cast<QMessageBox*>(QApplication::activeModalWidget())) {
          warning = box->windowTitle();
          box->accept();
        }
      });
      connect->click();
      QCoreApplication::processEvents();
    };
    const QString overlong = QStringLiteral("test:overlong:") + QString(73, QLatin1Char('x'));
    QCOMPARE(overlong.size(), 87);
    const QString wide(32, QChar(0x00e9));  // 32 characters, 64 UTF-8 bytes
    for (const auto& rejected : {overlong, wide, QStringLiteral("test:a test:b")}) {
      connectEntry(rejected);
      QCOMPARE(warning, QStringLiteral("Invalid Curve Name"));
      QVERIFY(!model.curves[0].nameSet);
      QCOMPARE(row->text(), QString());
      QCOMPARE(entry->text(), rejected);
      QCOMPARE(changed.count(), 0);
      QCOMPARE(acquisition.count(), 0);
    }
    const QString longest = QStringLiteral("test:longest:") + QString(50, QLatin1Char('x'));
    QCOMPARE(longest.toUtf8().size(), int(striptool::kMaximumCurveNameLength));
    connectEntry(longest);
    QVERIFY(warning.isEmpty());
    QVERIFY(model.curves[0].nameSet);
    QCOMPARE(QString::fromStdString(model.curves[0].name), longest);
    QCOMPARE(entry->text(), QString());
    QCOMPARE(acquisition.count(), 1);
  }
  void overlongCurveRowNameIsRejectedBeforeSave() {
    // The file format limits a name to 63 UTF-8 bytes. A row name that fits
    // the editor in characters but not in bytes, or a pasted name longer than
    // the limit, is reported and leaves the curve unchanged so Save still works.
    auto model = striptool::makeDefaultModel();
    model.curves[0].name = "test:kept";
    model.curves[0].nameSet = true;
    striptool::ControlsWindow controls(&model);
    controls.show();
    QSignalSpy changed(&controls, &striptool::ControlsWindow::modelChanged);
    QSignalSpy acquisition(&controls,
                           &striptool::ControlsWindow::acquisitionConfigurationChanged);
    auto* row = controls.findChild<QLineEdit*>(QStringLiteral("curveName0"));
    QVERIFY(row);
    QString title;
    QString warning;
    const auto applyRow = [&] {
      title.clear();
      warning.clear();
      QTimer::singleShot(0, &controls, [&title, &warning] {
        if (auto* box = qobject_cast<QMessageBox*>(QApplication::activeModalWidget())) {
          title = box->windowTitle();
          warning = box->text();
          box->accept();
        }
      });
      QTest::keyClick(row, Qt::Key_Return);
      QCoreApplication::processEvents();
    };
    const auto savable = [&model] {
      std::ostringstream output;
      return striptool::writeConfiguration(output, model);
    };
    const QString wide(40, QChar(0x00e9));  // 40 characters, 80 UTF-8 bytes
    row->selectAll();
    for (const QChar character : wide)
      QTest::sendKeyEvent(QTest::Click, row, Qt::Key_unknown, QString(character),
                          Qt::NoModifier);
    QCOMPARE(row->text(), wide);
    QCOMPARE(row->text().toUtf8().size(), 80);
    const QString pasted = QStringLiteral("test:pasted:") + QString(58, QLatin1Char('p'));
    for (const auto& rejected : {wide, pasted}) {
      if (rejected != wide) row->setText(rejected);
      QCOMPARE(row->text(), rejected);
      applyRow();
      QCOMPARE(title, QStringLiteral("Invalid Curve Name"));
      QVERIFY2(warning.contains(QStringLiteral("at most 63 bytes")), qPrintable(warning));
      QCOMPARE(model.curves[0].name, std::string("test:kept"));
      QVERIFY(model.curves[0].nameSet);
      QCOMPARE(row->text(), rejected);
      QCOMPARE(changed.count(), 0);
      QCOMPARE(acquisition.count(), 0);
      QVERIFY(savable());
    }
    const QString longest = QStringLiteral("test:longest:") + QString(50, QLatin1Char('x'));
    QCOMPARE(longest.toUtf8().size(), int(striptool::kMaximumCurveNameLength));
    row->setText(QStringLiteral("bad") + QChar(0) + QStringLiteral("pv"));
    applyRow();
    QCOMPARE(title, QStringLiteral("Invalid Curve Name"));
    QCOMPARE(model.curves[0].name, std::string("test:kept"));
    QCOMPARE(changed.count(), 0);
    row->selectAll();
    QTest::keyClicks(row, longest);
    applyRow();
    QVERIFY(title.isEmpty());
    QCOMPARE(QString::fromStdString(model.curves[0].name), longest);
    QCOMPARE(changed.count(), 1);
    QCOMPARE(acquisition.count(), 1);
    QVERIFY(savable());
  }
  void qtedmMiddleButtonDropsReachBothScreens() {
    const QString qtedm = qEnvironmentVariable("QTSTRIPTOOL_TEST_QTEDM");
    const QString driver = qEnvironmentVariable("QTSTRIPTOOL_TEST_DRAG_DRIVER");
    if (qtedm.isEmpty() || driver.isEmpty() ||
        QApplication::platformName() != QStringLiteral("xcb"))
      QSKIP("Run test-qtedm-drop under X11 with QtEDM and the mouse driver.");
    striptool::MainWindow window;
    window.move(400, 200);
    window.controlsWindow()->move(400, 200);
    QProcess source;
    const auto stopSource = qScopeGuard([&source] {
      source.terminate();
      if (!source.waitForFinished(3000)) {
        source.kill();
        source.waitForFinished(3000);
      }
    });
    source.start(qtedm, {QStringLiteral("-x"),
                         QFileInfo(QStringLiteral("tests/pv_drag_source.adl")).absoluteFilePath()});
    QVERIFY(source.waitForStarted());
    for (QWidget* target : {static_cast<QWidget*>(window.controlsWindow()),
                             static_cast<QWidget*>(&window)}) {
      target->show();
      QApplication::processEvents();
      QProcess mouse;
      mouse.start(driver, {QString::number(target->winId())});
      QVERIFY(mouse.waitForStarted());
      QTRY_VERIFY_WITH_TIMEOUT(mouse.state() == QProcess::NotRunning, 10000);
      QCOMPARE(mouse.exitCode(), 0);
      QTRY_VERIFY_WITH_TIMEOUT(window.model().curves[0].nameSet, 3000);
      QCOMPARE(window.model().curves[0].name, std::string("qtedm:drop"));
      QVERIFY(window.plotWidget()->model().curves[0].plotted);
      window.controlsWindow()->findChild<QPushButton*>(QStringLiteral("curveRemove0"))->click();
      target->hide();
    }
    source.terminate();
    QVERIFY(source.waitForFinished());
    window.stopAcquisition();
  }
  void motifPvDropsUseRealMotifSource() {
    const QString source = qEnvironmentVariable("QTSTRIPTOOL_TEST_MOTIF_SOURCE");
    if (source.isEmpty() || QApplication::platformName() != QStringLiteral("xcb"))
      QSKIP("Run test-motif under X11 with the Motif drag source helper.");
    striptool::MainWindow window;
    window.show();
    window.showControls();
    QApplication::processEvents();
    int curve = 0;
    for (QWidget* target : {static_cast<QWidget*>(window.controlsWindow()),
                             static_cast<QWidget*>(&window)}) {
      QProcess sender;
      const QString pv = QStringLiteral("motif:test%1").arg(curve);
      sender.start(source, {QString::number(target->winId()), pv});
      QVERIFY(sender.waitForStarted());
      QTRY_VERIFY_WITH_TIMEOUT(window.model().curves[std::size_t(curve)].nameSet, 10000);
      QCOMPARE(window.model().curves[std::size_t(curve)].name, pv.toStdString());
      QVERIFY(window.plotWidget()->model().curves[std::size_t(curve)].plotted);
      QTRY_VERIFY_WITH_TIMEOUT(sender.state() == QProcess::NotRunning, 10000);
      QCOMPARE(sender.exitCode(), 0);
      ++curve;
    }
    QStringList remaining;
    for (int i = curve; i < int(striptool::kMaximumCurves); ++i)
      remaining.append(QStringLiteral("motif:fill%1").arg(i));
    QVERIFY(window.controlsWindow()->addPvs(remaining));
    QProcess rejected;
    rejected.start(source, {QString::number(window.winId()),
                            QStringLiteral("motif:overflow")});
    QVERIFY(rejected.waitForStarted());
    QTRY_VERIFY_WITH_TIMEOUT(rejected.state() == QProcess::NotRunning, 10000);
    QCOMPARE(rejected.exitCode(), 1);
    QCOMPARE(window.model().curves.back().name, std::string("motif:fill9"));
    window.stopAcquisition();
  }
  void controlsWindowEditsTheSharedModel() {
    auto model = striptool::makeDefaultModel();
    striptool::ControlsWindow controls(&model);
    QCOMPARE(controls.objectName(), QStringLiteral("controlsWindow"));
    QVERIFY(controls.width() >= 1200);
    auto* tabs = controls.findChild<QTabWidget*>(QStringLiteral("controlsTabs"));
    QVERIFY(tabs);
    QCOMPARE(tabs->count(), 3);
    for (int i = 0; i < int(striptool::kMaximumCurves); ++i) {
      auto* curveName = controls.findChild<QLineEdit*>(QStringLiteral("curveName") +
                                                       QString::number(i));
      QVERIFY(curveName);
      QVERIFY(curveName->minimumWidth() >= 220);
      QVERIFY(controls.findChild<QPushButton*>(QStringLiteral("curveModify") +
                                               QString::number(i)));
      QVERIFY(controls.findChild<QPushButton*>(QStringLiteral("curveRemove") +
                                               QString::number(i)));
    }
    QVERIFY(controls.findChild<QAction*>(QStringLiteral("openAction")));
    QVERIFY(controls.findChild<QAction*>(QStringLiteral("saveAction")));
    QVERIFY(controls.findChild<QAction*>(QStringLiteral("saveAsAction")));
    QVERIFY(controls.findChild<QAction*>(QStringLiteral("showGraphAction")));
    QVERIFY(controls.findChild<QAction*>(QStringLiteral("controlsAboutAction")));

    QSignalSpy changed(&controls, &striptool::ControlsWindow::modelChanged);
    QSignalSpy acquisition(
        &controls, &striptool::ControlsWindow::acquisitionConfigurationChanged);
    auto* entry = controls.findChild<QLineEdit*>(QStringLiteral("pvEntry"));
    entry->setText(QStringLiteral("test:controls:pv"));
    controls.findChild<QPushButton*>(QStringLiteral("connectButton"))->click();
    QVERIFY(model.curves[0].nameSet);
    QCOMPARE(QString::fromStdString(model.curves[0].name),
             QStringLiteral("test:controls:pv"));
    QVERIFY(model.curves[0].plotted);
    QCOMPARE(changed.count(), 1);
    QCOMPARE(acquisition.count(), 1);

    controls.findChild<QLineEdit*>(QStringLiteral("curveMinimum0"))
        ->setText(QStringLiteral("1.25"));
    controls.findChild<QLineEdit*>(QStringLiteral("curveMaximum0"))
        ->setText(QStringLiteral("24.5"));
    controls.findChild<QComboBox*>(QStringLiteral("curveScale0"))->setCurrentIndex(1);
    controls.findChild<QPushButton*>(QStringLiteral("curveModify0"))->click();
    QCOMPARE(model.curves[0].minimum, 1.25);
    QCOMPARE(model.curves[0].maximum, 24.5);
    QCOMPARE(model.curves[0].scale, striptool::ScaleMode::Log10);
    QCOMPARE(acquisition.count(), 1);

    controls.findChild<QSpinBox*>(QStringLiteral("sampleCount"))->setValue(2048);
    QCOMPARE(model.timing.numberOfSamples, 2048);
    QCOMPARE(acquisition.count(), 2);
    controls.findChild<QComboBox*>(QStringLiteral("xGridMode"))->setCurrentIndex(2);
    QCOMPARE(model.graph.xGrid, striptool::GridMode::All);
    QCOMPARE(acquisition.count(), 2);

    controls.findChild<QPushButton*>(QStringLiteral("curveRemove0"))->click();
    QVERIFY(!model.curves[0].nameSet);
    QCOMPARE(acquisition.count(), 3);
  }
  void typedTimingValuesApplyOnceWhenEntered() {
    // Intermediate values such as the "9" of "9000" must not resize buffers.
    auto model = striptool::makeDefaultModel();
    striptool::ControlsWindow controls(&model);
    QSignalSpy acquisition(&controls,
                           &striptool::ControlsWindow::acquisitionConfigurationChanged);
    for (const auto& [name, typed] :
         {std::pair{QStringLiteral("sampleCount"), QStringLiteral("9000")},
          std::pair{QStringLiteral("timespanSeconds"), QStringLiteral("3600")}}) {
      auto* editor = controls.findChild<QSpinBox*>(name);
      QVERIFY(editor);
      acquisition.clear();
      editor->selectAll();
      QTest::keyClicks(editor, typed);
      QCOMPARE(acquisition.count(), 0);
      QTest::keyClick(editor, Qt::Key_Return);
      QCOMPARE(acquisition.count(), 1);
    }
    QCOMPARE(model.timing.numberOfSamples, 9000);
    QCOMPARE(model.timing.timespanSeconds, 3600U);
  }
  void plotRendersModelTitle() {
    auto model = striptool::makeDefaultModel();
    model.title = "Beam Study";
    striptool::PlotWidget plot;
    plot.resize(800, 500);
    plot.setModel(model);

    QImage image(plot.size(), QImage::Format_ARGB32_Premultiplied);
    image.fill(Qt::transparent);
    plot.render(&image);

    int titlePixels = 0;
    for (int y = 6; y < 30; ++y)
      for (int x = 72; x < 622; ++x) {
        const QColor pixel = image.pixelColor(x, y);
        if (pixel.red() < 120 && pixel.green() < 120 && pixel.blue() < 120)
          ++titlePixels;
      }
    QVERIFY2(titlePixels > 20, "The model title was not rendered above the plot");
  }
  void appearanceTitleEditsAndPersists() {
    auto model = striptool::makeDefaultModel();
    QVERIFY(model.title.empty());
    striptool::ControlsWindow controls(&model);
    auto* title = controls.findChild<QLineEdit*>(QStringLiteral("plotTitle"));
    QVERIFY(title);
    QVERIFY(title->text().isEmpty());
    QSignalSpy changed(&controls, &striptool::ControlsWindow::modelChanged);
    title->setText(QStringLiteral("Beam Study"));
    emit title->editingFinished();
    QCOMPARE(model.title, std::string("Beam Study"));
    QCOMPARE(changed.count(), 1);

    std::ostringstream output;
    QVERIFY(striptool::writeConfiguration(output, model));
    QVERIFY(output.str().find("Strip.Title") != std::string::npos);
    auto roundTripped = striptool::makeDefaultModel();
    std::istringstream input(output.str());
    QVERIFY(striptool::readConfiguration(input, roundTripped).success);
    QCOMPARE(roundTripped.title, model.title);
  }
  void curveLimitEditorsFitLongValues() {
    auto model = striptool::makeDefaultModel();
    model.curves[0].minimum = -1.234567890123456e+100;
    model.curves[0].maximum = 1.234567890123456e+100;
    striptool::ControlsWindow controls(&model);
    auto* minimum = controls.findChild<QLineEdit*>(QStringLiteral("curveMinimum0"));
    auto* maximum = controls.findChild<QLineEdit*>(QStringLiteral("curveMaximum0"));
    QVERIFY(minimum);
    QVERIFY(maximum);
    QCOMPARE(minimum->text(), QString::number(model.curves[0].minimum, 'g', 16));
    QCOMPARE(maximum->text(), QString::number(model.curves[0].maximum, 'g', 16));
    QVERIFY(minimum->minimumWidth() >=
            minimum->fontMetrics().horizontalAdvance(minimum->text()) + 20);
    QVERIFY(maximum->minimumWidth() >=
            maximum->fontMetrics().horizontalAdvance(maximum->text()) + 20);
  }
  void returnInCurveFieldsAppliesModify() {
    auto model = striptool::makeDefaultModel();
    striptool::ControlsWindow controls(&model);
    controls.show();
    auto* name = controls.findChild<QLineEdit*>(QStringLiteral("curveName0"));
    auto* minimum = controls.findChild<QLineEdit*>(QStringLiteral("curveMinimum0"));
    auto* maximum = controls.findChild<QLineEdit*>(QStringLiteral("curveMaximum0"));
    QVERIFY(name);
    QVERIFY(minimum);
    QVERIFY(maximum);
    QSignalSpy changed(&controls, &striptool::ControlsWindow::modelChanged);
    QSignalSpy acquisition(
        &controls, &striptool::ControlsWindow::acquisitionConfigurationChanged);

    name->setText(QStringLiteral("first:pv"));
    QTest::keyClick(name, Qt::Key_Return);
    QCOMPARE(model.curves[0].name, std::string("first:pv"));
    QCOMPARE(changed.count(), 1);
    QCOMPARE(acquisition.count(), 1);

    minimum->setText(QStringLiteral("2.5"));
    QTest::keyClick(minimum, Qt::Key_Return);
    QCOMPARE(model.curves[0].minimum, 2.5);
    QVERIFY(model.curves[0].minimumSet);
    QCOMPARE(changed.count(), 2);
    QCOMPARE(acquisition.count(), 1);

    maximum->setText(QStringLiteral("25"));
    QTest::keyClick(maximum, Qt::Key_Return);
    QCOMPARE(model.curves[0].maximum, 25.0);
    QVERIFY(model.curves[0].maximumSet);
    QCOMPARE(changed.count(), 3);
    QCOMPARE(acquisition.count(), 1);

    name->setText(QStringLiteral("replacement:pv"));
    QTest::keyClick(name, Qt::Key_Return);
    QCOMPARE(model.curves[0].name, std::string("replacement:pv"));
    QCOMPARE(acquisition.count(), 2);
  }
  void curveLimitEditorsPreserveScientificValues() {
    auto model = striptool::makeDefaultModel();
    model.curves[0].name = "test:limits";
    model.curves[0].nameSet = true;
    model.curves[0].minimum = 1e-50;
    model.curves[0].maximum = 1e50;
    model.curves[0].minimumSet = true;
    model.curves[0].maximumSet = true;
    striptool::ControlsWindow controls(&model);
    auto* minimum = controls.findChild<QLineEdit*>(QStringLiteral("curveMinimum0"));
    auto* maximum = controls.findChild<QLineEdit*>(QStringLiteral("curveMaximum0"));
    QCOMPARE(minimum->text().toDouble(), 1e-50);
    QCOMPARE(maximum->text().toDouble(), 1e50);
    controls.findChild<QPushButton*>(QStringLiteral("curveModify0"))->click();
    QCOMPARE(model.curves[0].minimum, 1e-50);
    QCOMPARE(model.curves[0].maximum, 1e50);
    minimum->setText(QStringLiteral("2e-50"));
    controls.findChild<QPushButton*>(QStringLiteral("curveModify0"))->click();
    QCOMPARE(model.curves[0].minimum, 2e-50);
    QCOMPARE(model.curves[0].maximum, 1e50);
  }
  void metadataRefreshPreservesPendingCurveEdits() {
    auto model = striptool::makeDefaultModel();
    model.curves[0].name = "original:pv";
    model.curves[0].nameSet = true;
    striptool::ControlsWindow controls(&model);
    auto* name = controls.findChild<QLineEdit*>(QStringLiteral("curveName0"));
    auto* precision = controls.findChild<QSpinBox*>(QStringLiteral("curvePrecision0"));
    auto* minimum = controls.findChild<QLineEdit*>(QStringLiteral("curveMinimum0"));
    auto* maximum = controls.findChild<QLineEdit*>(QStringLiteral("curveMaximum0"));
    name->setText(QStringLiteral("pending:pv"));
    precision->setValue(6);
    minimum->setText(QStringLiteral("3.5"));
    model.curves[0].precision = 9;
    model.curves[0].minimum = 2.0;
    model.curves[0].maximum = 20.0;
    controls.refreshCurveMetadata(0);
    QCOMPARE(name->text(), QStringLiteral("pending:pv"));
    QCOMPARE(precision->value(), 6);
    QCOMPARE(minimum->text(), QStringLiteral("3.5"));
    QCOMPARE(maximum->text().toDouble(), 20.0);
    controls.findChild<QPushButton*>(QStringLiteral("curveModify0"))->click();
    QCOMPARE(model.curves[0].name, std::string("pending:pv"));
    QCOMPARE(model.curves[0].precision, 6);
    QCOMPARE(model.curves[0].minimum, 3.5);
    QCOMPARE(model.curves[0].maximum, 20.0);
  }
  void reopeningControlsPreservesPendingEdits() {
    striptool::MainWindow window;
    auto* controls = window.controlsWindow();
    auto* name = controls->findChild<QLineEdit*>(QStringLiteral("curveName0"));
    name->setText(QStringLiteral("draft:pv"));
    window.showControls();
    controls->hide();
    window.showControls();
    QCOMPARE(name->text(), QStringLiteral("draft:pv"));
    QVERIFY(!window.model().curves[0].nameSet);
  }
  void removingCurvePreservesOtherPendingEdits() {
    auto model = striptool::makeDefaultModel();
    model.curves[0].name = "remove:pv";
    model.curves[0].nameSet = true;
    model.curves[1].name = "keep:pv";
    model.curves[1].nameSet = true;
    striptool::ControlsWindow controls(&model);
    auto* pendingName = controls.findChild<QLineEdit*>(QStringLiteral("curveName1"));
    auto* pendingMinimum = controls.findChild<QLineEdit*>(QStringLiteral("curveMinimum1"));
    pendingName->setText(QStringLiteral("draft:pv"));
    pendingMinimum->setText(QStringLiteral("2.5"));
    controls.findChild<QPushButton*>(QStringLiteral("curveRemove0"))->click();
    QVERIFY(!model.curves[0].nameSet);
    QCOMPARE(pendingName->text(), QStringLiteral("draft:pv"));
    QCOMPARE(pendingMinimum->text(), QStringLiteral("2.5"));
    controls.findChild<QPushButton*>(QStringLiteral("curveModify1"))->click();
    QCOMPARE(model.curves[1].name, std::string("draft:pv"));
    QCOMPARE(model.curves[1].minimum, 2.5);
  }
  void plotCheckboxHidesCurveWithoutModify() {
    // Unchecking Plot must hide the curve at once, as in the Motif dialog,
    // without applying the row's other pending edits or reconnecting.
    auto model = striptool::makeDefaultModel();
    model.curves[0].name = "toggle:pv";
    model.curves[0].nameSet = true;
    striptool::MainWindow window(model);
    auto* controls = window.controlsWindow();
    QSignalSpy acquisition(controls,
                           &striptool::ControlsWindow::acquisitionConfigurationChanged);
    auto* plotted = controls->findChild<QCheckBox*>(QStringLiteral("curvePlotted0"));
    auto* pendingMinimum = controls->findChild<QLineEdit*>(QStringLiteral("curveMinimum0"));
    QVERIFY(plotted->isChecked());
    pendingMinimum->setText(QStringLiteral("2.5"));
    plotted->click();
    QVERIFY(!window.model().curves[0].plotted);
    QVERIFY(!window.plotWidget()->model().curves[0].plotted);
    QVERIFY(!window.model().curves[0].minimumSet);
    QCOMPARE(pendingMinimum->text(), QStringLiteral("2.5"));
    QCOMPARE(acquisition.count(), 0);
    plotted->click();
    QVERIFY(window.plotWidget()->model().curves[0].plotted);
    QCOMPARE(acquisition.count(), 0);

    // On an empty row the box is a draft that Modify applies with the name.
    auto* draftPlotted = controls->findChild<QCheckBox*>(QStringLiteral("curvePlotted1"));
    draftPlotted->click();
    QVERIFY(!window.model().curves[1].nameSet);
    controls->findChild<QLineEdit*>(QStringLiteral("curveName1"))
        ->setText(QStringLiteral("hidden:pv"));
    controls->findChild<QPushButton*>(QStringLiteral("curveModify1"))->click();
    QVERIFY(window.plotWidget()->model().curves[1].nameSet);
    QVERIFY(!window.plotWidget()->model().curves[1].plotted);
  }
  void scaleSelectorAppliesWithoutModify() {
    // Like Plot, the scale selector changes an active curve at once and
    // leaves the row's other pending edits for Modify.
    auto model = striptool::makeDefaultModel();
    model.curves[0].name = "scale:pv";
    model.curves[0].nameSet = true;
    model.curves[1].name = "zero:pv";
    model.curves[1].nameSet = true;
    model.curves[1].minimum = 0.0;
    model.curves[1].minimumSet = true;
    striptool::MainWindow window(model);
    auto* controls = window.controlsWindow();
    QSignalSpy acquisition(controls,
                           &striptool::ControlsWindow::acquisitionConfigurationChanged);
    auto* scale = controls->findChild<QComboBox*>(QStringLiteral("curveScale0"));
    auto* pendingMinimum = controls->findChild<QLineEdit*>(QStringLiteral("curveMinimum0"));
    pendingMinimum->setText(QStringLiteral("2.5"));
    scale->setCurrentIndex(1);
    QCOMPARE(window.plotWidget()->model().curves[0].scale, striptool::ScaleMode::Log10);
    QVERIFY(!window.model().curves[0].minimumSet);
    QCOMPARE(pendingMinimum->text(), QStringLiteral("2.5"));
    scale->setCurrentIndex(0);
    QCOMPARE(window.plotWidget()->model().curves[0].scale, striptool::ScaleMode::Linear);
    QCOMPARE(acquisition.count(), 0);

    // An applied manual limit that is not positive keeps the curve linear.
    auto* zeroScale = controls->findChild<QComboBox*>(QStringLiteral("curveScale1"));
    QString warning;
    QTimer::singleShot(0, controls, [&warning] {
      if (auto* box = qobject_cast<QMessageBox*>(QApplication::activeModalWidget())) {
        warning = box->windowTitle();
        box->accept();
      }
    });
    zeroScale->setCurrentIndex(1);
    QCoreApplication::processEvents();
    QCOMPARE(warning, QStringLiteral("Invalid Logarithmic Limit"));
    QCOMPARE(zeroScale->currentIndex(), 0);
    QCOMPARE(window.plotWidget()->model().curves[1].scale, striptool::ScaleMode::Linear);

    // On an empty row the selector is a draft that Modify applies.
    controls->findChild<QComboBox*>(QStringLiteral("curveScale2"))->setCurrentIndex(1);
    QVERIFY(!window.model().curves[2].nameSet);
    QCOMPARE(window.model().curves[2].scale, striptool::ScaleMode::Linear);
    controls->findChild<QLineEdit*>(QStringLiteral("curveName2"))
        ->setText(QStringLiteral("log:pv"));
    controls->findChild<QPushButton*>(QStringLiteral("curveModify2"))->click();
    QCOMPARE(window.plotWidget()->model().curves[2].scale, striptool::ScaleMode::Log10);
  }
  void mainAndControlWindowsShareOneModel() {
    striptool::MainWindow window;
    auto* controls = window.controlsWindow();
    auto* lineWidth = controls->findChild<QSpinBox*>(QStringLiteral("lineWidth"));
    lineWidth->setValue(7);
    QCOMPARE(window.model().graph.lineWidth, 7);
    QCOMPARE(window.plotWidget()->model().graph.lineWidth, 7);
    window.plotWidget()->addAnnotation({std::chrono::system_clock::now(),
                                        std::nullopt, "shared annotation"});
    QCOMPARE(window.model().annotations.size(), std::size_t{1});
    lineWidth->setValue(8);
    QCOMPARE(window.plotWidget()->model().annotations.size(), std::size_t{1});
    window.showControls();
    QVERIFY(controls->isVisible());
    controls->findChild<QAction*>(QStringLiteral("showGraphAction"))->trigger();
    QVERIFY(window.isVisible());
  }
  void controlsDismissAsksBeforeHidingTheLastWindow() {
    // Hiding Controls after Dismiss Graph would leave an invisible process
    // acquiring data. As in legacy StripTool, Dismiss then asks whether to
    // exit; with the graph shown it only hides Controls.
    striptool::MainWindow window;
    auto* controls = window.controlsWindow();
    auto* dismiss = controls->findChild<QAction*>(QStringLiteral("dismissControlsAction"));
    QVERIFY(dismiss);
    QString question;
    const auto dismissAndAnswer = [&](QMessageBox::StandardButton answer) {
      question.clear();
      QTimer::singleShot(0, controls, [&question, answer] {
        if (auto* box = qobject_cast<QMessageBox*>(QApplication::activeModalWidget())) {
          question = box->text();
          box->button(answer)->click();
        }
      });
      dismiss->trigger();
      QCoreApplication::processEvents();
    };
    window.show();
    window.showControls();
    dismissAndAnswer(QMessageBox::Yes);
    QVERIFY(question.isEmpty());
    QVERIFY(window.isVisible());
    QVERIFY(!controls->isVisible());

    window.findChild<QAction*>(QStringLiteral("dismissGraphAction"))->trigger();
    QVERIFY(!window.isVisible());
    QVERIFY(controls->isVisible());
    dismissAndAnswer(QMessageBox::No);
    QCOMPARE(question, QStringLiteral("This is the only remaining window and can't be "
                                      "dismissed. Do you want to exit?"));
    QVERIFY(controls->isVisible());
    QVERIFY(!window.isVisible());

    // Yes closes every window, so the real event loop quits instead of
    // running on with nothing visible.
    QTimer watchdog;
    watchdog.setSingleShot(true);
    connect(&watchdog, &QTimer::timeout, [] { QCoreApplication::exit(42); });
    watchdog.start(5000);
    QTimer::singleShot(0, controls, [&] { dismissAndAnswer(QMessageBox::Yes); });
    QCOMPARE(QApplication::exec(), 0);
    QVERIFY(!question.isEmpty());
    for (QWidget* topLevel : QApplication::topLevelWidgets())
      QVERIFY2(!topLevel->isVisible(), qPrintable(topLevel->objectName()));
  }
  void localChannelMetadataReachesControlsAndGraph() {
    auto model = striptool::makeDefaultModel();
    model.curves[0].name = "CPU_Usage";
    model.curves[0].nameSet = true;
    striptool::MainWindow window(model);
    window.startAcquisition();
    QTRY_COMPARE(QString::fromStdString(window.model().curves[0].units),
                 QStringLiteral("percent"));
    QCOMPARE(window.plotWidget()->model().curves[0].maximum, 100.0);
    QVERIFY(window.model().curves[0].unitsDiscovered);
    QVERIFY(window.model().curves[0].precisionDiscovered);
    QVERIFY(window.model().curves[0].minimumDiscovered);
    QVERIFY(window.model().curves[0].maximumDiscovered);
    QVERIFY(!window.model().curves[0].minimumSet);
    QVERIFY(!window.model().curves[0].maximumSet);
    QCOMPARE(window.controlsWindow()->findChild<QLabel*>(QStringLiteral("curveStatus0"))->text(),
             QStringLiteral("Live"));
    window.stopAcquisition();
    QCOMPARE(window.controlsWindow()->findChild<QLabel*>(QStringLiteral("curveStatus0"))->text(),
             QStringLiteral("Offline"));
  }
  void reloadingSameChannelRestoresDiscoveredMetadata() {
    auto model = striptool::makeDefaultModel();
    auto& curve = model.curves[0];
    curve.name = "CPU_Usage";
    curve.nameSet = true;
    striptool::MainWindow window(model);
    window.startAcquisition();
    QTRY_VERIFY(window.model().curves[0].unitsDiscovered);
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const auto path = directory.filePath(QStringLiteral("same.stp"));
    curve.maximumSet = true;
    curve.maximum = 75;
    QVERIFY(striptool::FileWorkflow::save(std::filesystem::u8path(path.toStdString()), model));
    QVERIFY(window.openConfiguration(path));
    QCOMPARE(window.model().curves[0].units, std::string("percent"));
    QCOMPARE(window.plotWidget()->model().curves[0].minimum, 0.0);
    QCOMPARE(window.model().curves[0].maximum, 75.0);
    QCOMPARE(window.controlsWindow()->findChild<QSpinBox*>(
                 QStringLiteral("curvePrecision0"))->value(), 2);
  }
  void replacingChannelDropsOnlyDiscoveredMetadata() {
    auto model = striptool::makeDefaultModel();
    auto& curve = model.curves[0];
    curve.name = "test:old";
    curve.nameSet = true;
    curve.comment = "Old channel";
    curve.commentDiscovered = true;
    curve.units = "V";
    curve.unitsDiscovered = true;
    curve.maximum = 50;
    curve.maximumDiscovered = true;
    curve.minimum = -10;
    curve.minimumSet = true;
    striptool::ControlsWindow controls(&model);
    auto* name = controls.findChild<QLineEdit*>(QStringLiteral("curveName0"));
    name->setText(QStringLiteral("test:new"));
    controls.findChild<QSpinBox*>(QStringLiteral("curvePrecision0"))->setValue(6);
    controls.findChild<QPushButton*>(QStringLiteral("curveModify0"))->click();
    QCOMPARE(curve.name, std::string("test:new"));
    QVERIFY(!curve.unitsDiscovered && !curve.maximumDiscovered && !curve.commentDiscovered);
    QCOMPARE(curve.units, striptool::CurveConfiguration{}.units);
    QCOMPARE(curve.maximum, striptool::CurveConfiguration{}.maximum);
    QVERIFY(curve.comment.empty() && name->toolTip().isEmpty());
    QCOMPARE(curve.minimum, -10.0);
    QVERIFY(curve.minimumSet && curve.precisionSet);
    QCOMPARE(curve.precision, 6);
  }
  void connectButtonKeepsUntouchedLimitsAutomatic() {
    striptool::MainWindow window;
    window.startAcquisition();
    auto* controls = window.controlsWindow();
    controls->findChild<QLineEdit*>(QStringLiteral("pvEntry"))
        ->setText(QStringLiteral("CPU_Usage"));
    controls->findChild<QPushButton*>(QStringLiteral("connectButton"))->click();
    QVERIFY(window.model().curves[0].nameSet);
    QVERIFY(!window.model().curves[0].minimumSet);
    QVERIFY(!window.model().curves[0].maximumSet);
    QTRY_COMPARE(QString::fromStdString(window.model().curves[0].units),
                 QStringLiteral("percent"));
    QCOMPARE(window.model().curves[0].minimum, 0.0);
    QCOMPARE(window.model().curves[0].maximum, 100.0);
    controls->findChild<QLineEdit*>(QStringLiteral("curveMinimum0"))
        ->setText(QStringLiteral("10"));
    controls->findChild<QPushButton*>(QStringLiteral("curveModify0"))->click();
    QVERIFY(window.model().curves[0].minimumSet);
    QCOMPARE(window.model().curves[0].minimum, 10.0);
  }
  void addingPvSilentlyBackfillsFiveMinutesFromArchiver() {
    striptool::MainWindow window;
    auto provider = std::make_unique<RecordingHistoryProvider>();
    auto* recording = provider.get();
    window.setHistoryProvider(std::move(provider));
    window.startAcquisition();
    auto* controls = window.controlsWindow();
    controls->findChild<QLineEdit*>(QStringLiteral("pvEntry"))
        ->setText(QStringLiteral("test:automatic-history"));
    const auto before = std::chrono::system_clock::now();
    controls->findChild<QPushButton*>(QStringLiteral("connectButton"))->click();
    const auto after = std::chrono::system_clock::now();
    QCOMPARE(recording->requests.size(), std::size_t{1});
    const auto request = recording->requests.front();
    QCOMPARE(request.channel, QStringLiteral("test:automatic-history"));
    QCOMPARE(request.range.end - request.range.start, std::chrono::minutes(5));
    QVERIFY(request.range.end >= before && request.range.end <= after);

    const auto archived = request.range.end - std::chrono::minutes(1);
    recording->succeed(request.id, request.channel,
                       {{archived, 42.0, 3, 2}});
    QCOMPARE(window.plotWidget()->curveSamples(0).size(), std::size_t{1});
    QCOMPARE(window.plotWidget()->curveSamples(0).front().timestamp, archived);
    QCOMPARE(window.plotWidget()->curveSamples(0).front().value, 42.0);

    controls->findChild<QLineEdit*>(QStringLiteral("pvEntry"))
        ->setText(QStringLiteral("test:automatic-failure"));
    controls->findChild<QPushButton*>(QStringLiteral("connectButton"))->click();
    QCOMPARE(recording->requests.size(), std::size_t{2});
    recording->fail(recording->requests.back().id);
    QVERIFY(window.findChildren<QMessageBox*>().isEmpty());

    controls->findChild<QLineEdit*>(QStringLiteral("pvEntry"))
        ->setText(QStringLiteral("CPU_Usage"));
    controls->findChild<QPushButton*>(QStringLiteral("connectButton"))->click();
    QCOMPARE(recording->requests.size(), std::size_t{2});
  }
  void historicalSelectionDoesNotFetchThroughToday() {
    using namespace std::chrono;
    striptool::MainWindow window;
    auto provider = std::make_unique<RecordingHistoryProvider>();
    auto* recording = provider.get();
    window.setHistoryProvider(std::move(provider));
    window.startAcquisition();
    QVERIFY(window.controlsWindow()->addPvs({QStringLiteral("test:selection")}));
    QCOMPARE(recording->requests.size(), std::size_t{1});
    const auto initial = recording->requests.front();
    recording->succeed(initial.id, initial.channel, {});

    const auto start = system_clock::from_time_t(1000000000);
    const striptool::TimeRange range{start, start + minutes(10)};
    QTimer::singleShot(0, &window, [range] {
      if (auto* dialog = qobject_cast<striptool::HistoryDialog*>(
              QApplication::activeModalWidget())) {
        dialog->setRange(range);
        dialog->accept();
      }
    });
    window.findChild<QAction*>(QStringLiteral("historyAction"))->trigger();
    QCOMPARE(recording->requests.size(), std::size_t{2});
    const auto requested = recording->requests.back();
    QCOMPARE(requested.range.start, range.start);
    QCOMPARE(requested.range.end, range.end);
    recording->succeed(requested.id, requested.channel, {{start, 12.0}});
    QTest::qWait(700);
    QCOMPARE(recording->requests.size(), std::size_t{2});

    // Extending either edge retrieves just the newly visible part.
    const auto earlier = start - minutes(5);
    window.plotWidget()->setVisibleTimeRange({earlier, range.end});
    QTRY_COMPARE(recording->requests.size(), std::size_t{3});
    const auto left = recording->requests.back();
    QCOMPARE(left.range.start, earlier);
    QCOMPARE(left.range.end, start);
    recording->succeed(left.id, left.channel, {});
    const auto later = range.end + minutes(2);
    window.plotWidget()->setVisibleTimeRange({earlier, later});
    QTRY_COMPARE(recording->requests.size(), std::size_t{4});
    QCOMPARE(recording->requests.back().range.start, range.end);
    QCOMPARE(recording->requests.back().range.end, later);
    const auto right = recording->requests.back();
    recording->succeed(right.id, right.channel, {});

    // A pan to another detached window must not fetch the intervening years.
    const striptool::TimeRange next{later + hours(1), later + hours(2)};
    window.plotWidget()->setVisibleTimeRange(next);
    QTRY_COMPARE(recording->requests.size(), std::size_t{5});
    QCOMPARE(recording->requests.back().range.start, next.start);
    QCOMPARE(recording->requests.back().range.end, next.end);
  }
  void clearDataCancelsPendingHistory() {
    striptool::MainWindow window;
    auto provider = std::make_unique<RecordingHistoryProvider>();
    auto* recording = provider.get();
    window.setHistoryProvider(std::move(provider));
    window.startAcquisition();
    QVERIFY(window.controlsWindow()->addPvs({QStringLiteral("test:clear")}));
    QCOMPARE(recording->requests.size(), std::size_t{1});
    const auto pending = recording->requests.front();
    auto* clear = window.findChild<QAction*>(QStringLiteral("clearDataAction"));
    QVERIFY(clear);
    clear->trigger();
    recording->succeed(pending.id, pending.channel, {{pending.range.start, 5.0}});
    QVERIFY(window.plotWidget()->curveSamples(0).empty());
    QCOMPARE(recording->cancelled.size(), std::size_t{1});
    QCOMPARE(recording->cancelled.front(), pending.id);
    QTest::qWait(700);  // Let the delayed view-extension check run.
    QCOMPARE(recording->requests.size(), std::size_t{1});
    window.plotWidget()->zoom(2.0);
    QTRY_COMPARE(recording->requests.size(), std::size_t{2});
    window.stopAcquisition();
    QCOMPARE(recording->cancelled.back(), recording->requests.back().id);
  }
  void zoomingOutExtendsArchivedHistory() {
    striptool::MainWindow window;
    auto provider = std::make_unique<RecordingHistoryProvider>();
    auto* recording = provider.get();
    window.setHistoryProvider(std::move(provider));
    window.resize(1000, 700);
    window.show();
    QVERIFY(QTest::qWaitForWindowExposed(&window));
    window.startAcquisition();
    auto* controls = window.controlsWindow();
    auto* entry = controls->findChild<QLineEdit*>(QStringLiteral("pvEntry"));
    auto* connect = controls->findChild<QPushButton*>(QStringLiteral("connectButton"));
    entry->setText(QStringLiteral("test:extend-history"));
    connect->click();
    entry->setText(QStringLiteral("CPU_Usage"));
    connect->click();
    QCOMPARE(recording->requests.size(), std::size_t{1});
    const auto first = recording->requests.front();
    auto* plot = window.plotWidget();

    // A zoom while the startup backfill is pending waits for that request.
    plot->zoom(4.0);
    QVERIFY(plot->autoScroll());
    QTest::qWait(700);
    QCOMPARE(recording->requests.size(), std::size_t{1});
    recording->succeed(first.id, first.channel,
                       {{first.range.start + std::chrono::seconds(1), 1.0, 0, 0}});
    QTRY_COMPARE(recording->requests.size(), std::size_t{2});
    const auto second = recording->requests.back();
    QCOMPARE(second.channel, first.channel);
    QCOMPARE(second.range.end, first.range.start);
    QVERIFY(second.range.start <= plot->visibleTimeRange().start);
    QVERIFY(first.range.start - second.range.start > std::chrono::minutes(14));
    const auto older = second.range.start + std::chrono::seconds(1);
    recording->succeed(second.id, second.channel, {{older, 2.0, 0, 0}});
    QCOMPARE(plot->curveSamples(0).size(), std::size_t{2});
    QCOMPARE(plot->curveSamples(0).front().timestamp, older);

    // A view inside the covered span requests nothing.
    plot->zoom(0.5);
    QTest::qWait(700);
    QCOMPARE(recording->requests.size(), std::size_t{2});

    // Panning further back requests only the uncovered span. Failure stays
    // silent and the same span is not requested again.
    plot->pan(-2.0);
    QTRY_COMPARE(recording->requests.size(), std::size_t{3});
    const auto third = recording->requests.back();
    QCOMPARE(third.range.end, second.range.start);
    QCOMPARE(third.range.start, plot->visibleTimeRange().start);
    recording->fail(third.id);
    QVERIFY(window.findChildren<QMessageBox*>().isEmpty());
    plot->pan(0.5);
    QTest::qWait(700);
    QCOMPARE(recording->requests.size(), std::size_t{3});
  }
  void resetViewUsesProviderLimitsWithoutManualEdits() {
    striptool::MainWindow window;
    window.startAcquisition();
    auto* controls = window.controlsWindow();
    controls->findChild<QLineEdit*>(QStringLiteral("pvEntry"))
        ->setText(QStringLiteral("CPU_Usage"));
    controls->findChild<QPushButton*>(QStringLiteral("connectButton"))->click();
    QTRY_COMPARE(window.model().curves[0].minimum, 0.0);
    QTRY_COMPARE(window.model().curves[0].maximum, 100.0);
    QVERIFY(!window.model().curves[0].minimumSet);
    QVERIFY(!window.model().curves[0].maximumSet);

    const auto now = std::chrono::system_clock::now();
    window.plotWidget()->setCurveSamples(0, {
        {now - std::chrono::seconds(1), 45.0, 0, 0},
        {now, 55.0, 0, 0}});
    window.plotWidget()->autoScale();
    QVERIFY(window.plotWidget()->valueRange(0).minimum > 0.0);
    QVERIFY(window.plotWidget()->valueRange(0).maximum < 100.0);

    auto* autoScaleAction =
        window.findChild<QAction*>(QStringLiteral("autoScaleAction"));
    QVERIFY(autoScaleAction->isChecked());
    window.findChild<QAction*>(QStringLiteral("resetAction"))->trigger();
    QVERIFY(!autoScaleAction->isChecked());
    QCOMPARE(window.plotWidget()->valueRange(0).minimum, 0.0);
    QCOMPARE(window.plotWidget()->valueRange(0).maximum, 100.0);
    autoScaleAction->trigger();
    QVERIFY(autoScaleAction->isChecked());
    QVERIFY(window.plotWidget()->valueRange(0).minimum > 0.0);
    QVERIFY(window.plotWidget()->valueRange(0).maximum < 100.0);
    autoScaleAction->trigger();
    QVERIFY(!autoScaleAction->isChecked());
    QCOMPARE(window.plotWidget()->valueRange(0).minimum, 0.0);
    QCOMPARE(window.plotWidget()->valueRange(0).maximum, 100.0);

    auto model = striptool::makeDefaultModel();
    model.curves[0].name = "first:pv";
    model.curves[0].nameSet = true;
    model.curves[1].name = "second:pv";
    model.curves[1].nameSet = true;
    model.curves[1].minimum = -20.0;
    model.curves[1].maximum = 20.0;
    striptool::PlotWidget secondCurvePlot;
    secondCurvePlot.setModel(model);
    secondCurvePlot.setCurveSamples(1, {
        {now - std::chrono::seconds(1), 4.0, 0, 0},
        {now, 6.0, 0, 0}});
    secondCurvePlot.autoScale();
    QVERIFY(secondCurvePlot.valueRange(1).minimum > -20.0);
    QVERIFY(secondCurvePlot.valueRange(1).maximum < 20.0);
    secondCurvePlot.resetVerticalView();
    QCOMPARE(secondCurvePlot.valueRange(1).minimum, -20.0);
    QCOMPARE(secondCurvePlot.valueRange(1).maximum, 20.0);
  }
  void newCurveInheritsGlobalConfiguredLimitMode() {
    auto model = striptool::makeDefaultModel();
    model.curves[0].name = "first:pv";
    model.curves[0].nameSet = true;
    model.curves[0].minimum = 0.0;
    model.curves[0].maximum = 100.0;
    striptool::PlotWidget plot;
    plot.setModel(model);
    const auto now = std::chrono::system_clock::now();
    plot.setCurveSamples(0, {{now, 50.0, 0, 0}});
    plot.autoScale();
    QVERIFY(plot.valueRange(0).minimum > 0.0);
    QVERIFY(plot.valueRange(0).maximum < 100.0);
    plot.resetVerticalView();
    QCOMPARE(plot.valueRange(0).minimum, 0.0);
    QCOMPARE(plot.valueRange(0).maximum, 100.0);

    model.curves[1].name = "second:pv";
    model.curves[1].nameSet = true;
    model.curves[1].minimum = -20.0;
    model.curves[1].maximum = 20.0;
    plot.setModel(model);
    plot.setCurveSamples(1, {{now, 5.0, 0, 0}});
    QCOMPARE(plot.valueRange(0).minimum, 0.0);
    QCOMPARE(plot.valueRange(0).maximum, 100.0);
    QCOMPARE(plot.valueRange(1).minimum, -20.0);
    QCOMPARE(plot.valueRange(1).maximum, 20.0);

    plot.autoScale();
    QVERIFY(plot.valueRange(0).minimum > 0.0);
    QVERIFY(plot.valueRange(0).maximum < 100.0);
    QVERIFY(plot.valueRange(1).minimum > -20.0);
    QVERIFY(plot.valueRange(1).maximum < 20.0);
  }
  void addingCurveKeepsExistingAcquisitionHistory() {
    auto model = striptool::makeDefaultModel();
    model.curves[0].name = "CPU_Usage";
    model.curves[0].nameSet = true;
    striptool::MainWindow window(model);
    window.startAcquisition();
    QTRY_VERIFY_WITH_TIMEOUT(!window.plotWidget()->curveSamples(0).empty(), 2500);
    const auto oldest = window.plotWidget()->curveSamples(0).front().timestamp;
    auto* controls = window.controlsWindow();
    controls->findChild<QLineEdit*>(QStringLiteral("pvEntry"))
        ->setText(QStringLiteral("CPU_Usage"));
    controls->findChild<QPushButton*>(QStringLiteral("connectButton"))->click();
    QTRY_VERIFY_WITH_TIMEOUT(!window.plotWidget()->curveSamples(1).empty(), 2500);
    const auto& original = window.plotWidget()->curveSamples(0);
    QVERIFY(std::any_of(original.begin(), original.end(), [&](const auto& sample) {
      return sample.timestamp == oldest;
    }));
  }
  void displayRefreshBreaksArchivedHoldAfterEviction() {
    auto model = striptool::makeDefaultModel();
    model.curves[0].name = "CPU_Usage";
    model.curves[0].nameSet = true;
    model.timing.sampleIntervalSeconds = 0.02;
    model.timing.refreshIntervalSeconds = 0.02;
    model.timing.numberOfSamples = 3;
    striptool::MainWindow window(model);
    window.startAcquisition();
    auto* plot = window.plotWidget();
    QTRY_VERIFY_WITH_TIMEOUT(!plot->curveSamples(0).empty(), 2500);
    // CPU_Usage is never backfilled; join an archived sample directly so
    // each refresh joins history to the ring once it has wrapped.
    const auto archived = plot->curveSamples(0).front().timestamp - std::chrono::seconds(1);
    plot->joinHistoricalSamples(0, {{archived, 1000.0, 0, 0}});
    QTRY_VERIFY_WITH_TIMEOUT(plot->curveSamples(0).size() == 5, 2500);
    const auto& samples = plot->curveSamples(0);
    QCOMPARE(samples[0].timestamp, archived);
    QVERIFY(!samples[1].plotable);
    QVERIFY(samples[1].timestamp > archived);
    QVERIFY(samples[1].timestamp < samples[2].timestamp);
  }
  void openingConfigurationClearsPreviousAcquisitionData() {
    auto model = striptool::makeDefaultModel();
    model.curves[0].name = "CPU_Usage";
    model.curves[0].nameSet = true;
    striptool::MainWindow window(model);
    window.startAcquisition();
    QTRY_VERIFY_WITH_TIMEOUT(!window.plotWidget()->curveSamples(0).empty(), 2500);
    const auto previous = window.plotWidget()->curveSamples(0).front().timestamp;
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const auto path = directory.filePath(QStringLiteral("same-pv.stp"));
    QString error;
    QVERIFY(window.saveConfiguration(path, &error));
    QVERIFY(window.openConfiguration(path, &error));
    QTRY_VERIFY_WITH_TIMEOUT(!window.plotWidget()->curveSamples(0).empty(), 2500);
    QVERIFY(window.plotWidget()->curveSamples(0).front().timestamp > previous);
  }
  void fileWorkflowIsTransactionalAndTracksRecentFiles() {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const auto root = std::filesystem::u8path(directory.path().toStdString());
    const auto path = root / "saved.stp";
    auto model = striptool::makeDefaultModel();
    model.timing.timespanSeconds = 123;
    model.timing.numberOfSamples = 2048;
    std::string error;
    QVERIFY(striptool::FileWorkflow::save(path, model, &error));
    QCOMPARE(model.filename, path.string());
    model.timing.timespanSeconds = 1;
    QVERIFY(striptool::FileWorkflow::open(path, model).success);
    QCOMPARE(model.timing.timespanSeconds, 123U);
    QCOMPARE(model.timing.numberOfSamples, 2048);
    QCOMPARE(model.filename, path.string());
    QVERIFY(model.title.empty());
    model.timing.sampleIntervalSeconds = -1.0;
    QVERIFY(!striptool::FileWorkflow::save(path, model, &error));
    auto saved = striptool::makeDefaultModel();
    QVERIFY(striptool::FileWorkflow::open(path, saved).success);
    QCOMPARE(saved.timing.timespanSeconds, 123U);
    auto recent = striptool::FileWorkflow::addRecent(
        {"one.stp", path.string(), "two.stp"}, path.string(), 3);
    QCOMPARE(recent.size(), std::size_t{3});
    QCOMPARE(recent.front(), path.string());
    QCOMPARE(recent[1], std::string("one.stp"));
    const auto before = model;
    QVERIFY(!striptool::FileWorkflow::open(root / "missing.stp", model).success);
    QCOMPARE(model.timing.timespanSeconds, before.timing.timespanSeconds);
    striptool::FileWorkflow::restoreDefaults(model);
    QCOMPARE(model.timing.timespanSeconds, 300U);
  }
  void archiverRequestsIdentifyApplicationVersion() {
    QTcpServer server;
    QVERIFY(server.listen(QHostAddress::LocalHost));
    QByteArray received;
    connect(&server, &QTcpServer::newConnection, &server, [&server, &received] {
      auto* socket = server.nextPendingConnection();
      connect(socket, &QTcpSocket::readyRead, socket,
              [socket, &received] { received += socket->readAll(); });
    });
    striptool::ArchiverHistoryProvider provider(
        QStringLiteral("http://127.0.0.1:%1").arg(server.serverPort()));
    const auto now = std::chrono::system_clock::now();
    const auto id = provider.request(QStringLiteral("test:agent"),
                                     {now - std::chrono::minutes(1), now});
    QTRY_VERIFY(received.contains("\r\n\r\n"));
    const QByteArray agent =
        "User-Agent: qtstriptool/" + striptool::applicationVersion().toLatin1() + "\r\n";
    QVERIFY2(received.contains(agent), received.constData());
    provider.cancel(id);
  }
  void archiverRequestsEncodePlusInPvNames() {
    // The Archiver's servlet container form-decodes the query: a literal '+'
    // arrives as a space, and "%XX" in a name must not pass as an escape.
    const auto formDecodedPv = [](const QByteArray& query) {
      for (const QByteArray& item : query.split('&'))
        if (item.startsWith("pv="))
          return QUrl::fromPercentEncoding(item.mid(3).replace('+', ' '));
      return QString();
    };
    const auto now = std::chrono::system_clock::now();
    const striptool::TimeRange range{now - std::chrono::minutes(1), now};
    const QByteArray plus = striptool::ArchiverHistoryProvider::requestUrl(
        QStringLiteral("http://archive.example/retrieval"), QStringLiteral("S:I+B"), range)
        .query(QUrl::FullyEncoded).toLatin1();
    QVERIFY2(plus.contains("%2B"), plus.constData());
    QCOMPARE(formDecodedPv(plus), QStringLiteral("lastSample_1(S:I+B)"));
    const QByteArray percent = striptool::ArchiverHistoryProvider::requestUrl(
        QStringLiteral("http://archive.example/retrieval"), QStringLiteral("A%41B"), range)
        .query(QUrl::FullyEncoded).toLatin1();
    QVERIFY2(percent.contains("%2541"), percent.constData());
    QCOMPARE(formDecodedPv(percent), QStringLiteral("lastSample_1(A%41B)"));

    QTcpServer server;
    QVERIFY(server.listen(QHostAddress::LocalHost));
    QByteArray received;
    connect(&server, &QTcpServer::newConnection, &server, [&server, &received] {
      auto* socket = server.nextPendingConnection();
      connect(socket, &QTcpSocket::readyRead, socket,
              [socket, &received] { received += socket->readAll(); });
    });
    striptool::ArchiverHistoryProvider provider(
        QStringLiteral("http://127.0.0.1:%1").arg(server.serverPort()));
    const auto id = provider.request(QStringLiteral("S:I+B"), range);
    QTRY_VERIFY(received.contains("\r\n\r\n"));
    const QByteArray line = received.left(received.indexOf("\r\n"));
    const int query = line.indexOf('?');
    const int version = line.lastIndexOf(" HTTP/");
    QVERIFY2(query > 0 && version > query, line.constData());
    const QByteArray wire = line.mid(query + 1, version - query - 1);
    QVERIFY2(wire.contains("%2B") && !wire.contains('+'), line.constData());
    QCOMPARE(formDecodedPv(wire), QStringLiteral("lastSample_1(S:I+B)"));
    provider.cancel(id);
  }
  void exportReportsWriteFailures() {
    // /dev/full accepts open() but every write fails with ENOSPC.
    if (!QFileInfo::exists(QStringLiteral("/dev/full"))) QSKIP("/dev/full is unavailable");
    auto model = striptool::makeDefaultModel();
    model.curves[0].name = "export:full";
    model.curves[0].nameSet = true;
    striptool::CurveSamples samples;
    samples[0].push_back({std::chrono::system_clock::now(), 1.0, 0, 0});
    std::string error;
    QVERIFY(!striptool::ExportService::writeTextFile("/dev/full", model, samples, &error));
    QVERIFY(!error.empty());
    error.clear();
    QVERIFY(!striptool::ExportService::writeCsvFile("/dev/full", model, samples, &error));
    QVERIFY(!error.empty());
  }
  void exportsTextAndCsvData() {
    auto model = striptool::makeDefaultModel();
    model.curves[0].name = "pv,\"quoted\"";
    model.curves[0].nameSet = true;
    striptool::CurveSamples samples;
    samples[0].push_back({std::chrono::system_clock::from_time_t(0), 1.25, 2, 3});
    std::ostringstream text;
    QVERIFY(striptool::ExportService::writeText(text, model, samples));
    QVERIFY(text.str().find("pv,\"quoted\" 1.25 2 3") != std::string::npos);
    std::ostringstream csv;
    QVERIFY(striptool::ExportService::writeCsv(csv, model, samples));
    QVERIFY(csv.str().find("timestamp,curve,value,status,severity") == 0);
    QVERIFY(csv.str().find("\"pv,\"\"quoted\"\"\"") != std::string::npos);
  }
  void exportsCsvNeutralizesFormulaNames() {
    auto model = striptool::makeDefaultModel();
    model.curves[0].nameSet = true;
    striptool::CurveSamples samples;
    samples[0].push_back({std::chrono::system_clock::from_time_t(0), 1.0, 0, 0});
    for (const std::string name : {"=1+1", "+1+1", "-1+1", "@SUM(1,1)",
                                   u8"＝1+1", u8"＋1+1", u8"－1+1", u8"＠SUM(1,1)"}) {
      model.curves[0].name = name;
      std::ostringstream csv;
      QVERIFY(striptool::ExportService::writeCsv(csv, model, samples));
      QVERIFY2(csv.str().find("\"\t" + name + "\"") != std::string::npos,
               name.c_str());
    }
    model.curves[0].name = "ordinary:pv";
    std::ostringstream csv;
    QVERIFY(striptool::ExportService::writeCsv(csv, model, samples));
    QVERIFY(csv.str().find("\"ordinary:pv\"") != std::string::npos);
  }
  void sddsExportAvailabilityMatchesMenu() {
    striptool::MainWindow window;
    QCOMPARE(window.findChild<QAction*>(QStringLiteral("exportSddsAction")) != nullptr,
             striptool::ExportService::sddsAvailable());
#ifdef STRIPTOOL_HAVE_SDDS
    QVERIFY(striptool::ExportService::sddsAvailable());
#else
    QVERIFY(!striptool::ExportService::sddsAvailable());
    QTemporaryDir directory;
    const QString path = directory.filePath(QStringLiteral("unsupported.sdds"));
    QString error;
    QVERIFY(!window.exportData(path, striptool::ExportFormat::Sdds, &error));
    QVERIFY(error.contains(QStringLiteral("unavailable")));
    QVERIFY(!QFileInfo::exists(path));
#endif
  }
  void exportsSddsDataAndMetadata() {
#ifndef STRIPTOOL_HAVE_SDDS
    QSKIP("SDDS support is not compiled in");
#else
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const auto path = std::filesystem::u8path(
        directory.filePath(QStringLiteral("binary data.sdds")).toStdString());
    auto model = striptool::makeDefaultModel();
    model.curves[0].nameSet = true;
    model.curves[0].name = "ring:I";
    model.curves[0].units = "mA";
    model.curves[0].comment = "Beam current, \"measured\"";
    model.curves[2].nameSet = true;
    model.curves[2].name = "ring:V";
    model.curves[2].units = "V";
    model.curves[2].plotted = false;
    const auto epoch = std::chrono::system_clock::from_time_t(0);
    striptool::CurveSamples samples;
    const double exact = 1.2345678901234567;
    samples[0] = {{epoch, 2.0},
                  {epoch - std::chrono::milliseconds(250), exact},
                  {epoch, 3.0},
                  {epoch + std::chrono::milliseconds(250), 999, 0, 0, false},
                  {epoch + std::chrono::milliseconds(500), 4.0}};
    samples[2] = {{epoch + std::chrono::milliseconds(125), 5.0},
                  {epoch + std::chrono::milliseconds(250), std::numeric_limits<double>::quiet_NaN(), 1, 2},
                  {epoch + std::chrono::milliseconds(500), 6.0}};
    samples[1] = {{epoch + std::chrono::seconds(99), 123}}; // Unconfigured slot.
    std::string error = "old error";
    QVERIFY2(striptool::ExportService::writeSddsFile(path, model, samples, &error), error.c_str());
    QVERIFY(error.empty());
    SDDS_DATASET reader{};
    auto filename = path.string();
    QVERIFY(SDDS_InitializeInput(&reader, filename.data()));
    const auto cleanup = qScopeGuard([&] { SDDS_Terminate(&reader); });
    QCOMPARE(reader.layout.data_mode.mode, int32_t{SDDS_BINARY});
    QCOMPARE(reader.layout.n_columns, int32_t{3});
    QCOMPARE(QByteArray(reader.layout.column_definition[0].name), QByteArray("Time"));
    QCOMPARE(QByteArray(reader.layout.column_definition[0].units), QByteArray("seconds"));
    QCOMPARE(QByteArray(reader.layout.column_definition[1].name), QByteArray("ring:I"));
    QCOMPARE(QByteArray(reader.layout.column_definition[1].units), QByteArray("mA"));
    // SDDS readers retain namelist escapes in descriptions.
    QByteArray description(reader.layout.column_definition[1].description);
    description.replace("\\\"", "\"");
    QCOMPARE(description, QByteArray(model.curves[0].comment.c_str()));
    QCOMPARE(QByteArray(reader.layout.column_definition[2].name), QByteArray("ring:V"));
    for (int i = 0; i < 3; ++i)
      QCOMPARE(reader.layout.column_definition[i].type, int32_t{SDDS_DOUBLE});
    QVERIFY(SDDS_ReadPage(&reader) > 0);
    QCOMPARE(SDDS_CountRowsOfInterest(&reader), decltype(SDDS_CountRowsOfInterest(&reader)){5});
    std::string timeName = "Time", currentName = "ring:I", voltageName = "ring:V";
    double* time = SDDS_GetColumnInDoubles(&reader, timeName.data());
    double* current = SDDS_GetColumnInDoubles(&reader, currentName.data());
    double* voltage = SDDS_GetColumnInDoubles(&reader, voltageName.data());
    const auto freeColumns = qScopeGuard([&] { std::free(time); std::free(current); std::free(voltage); });
    QVERIFY(time && current && voltage);
    const double expectedTimes[] = {-0.25, 0, 0.125, 0.25, 0.5};
    for (int i = 0; i < 5; ++i) QCOMPARE(time[i], expectedTimes[i]);
    QCOMPARE(current[0], exact);
    QCOMPARE(current[1], 3.0);
    QVERIFY(std::isnan(current[2]));
    QVERIFY(std::isnan(current[3]));
    QCOMPARE(current[4], 4.0);
    QVERIFY(std::isnan(voltage[0]) && std::isnan(voltage[1]));
    QCOMPARE(voltage[2], 5.0);
    QVERIFY(std::isnan(voltage[3]));
    QCOMPARE(voltage[4], 6.0);
    QCOMPARE(SDDS_ReadPage(&reader), int32_t{-1});
#endif
  }
  void exportsEmptyAndExtremeSddsData() {
#ifndef STRIPTOOL_HAVE_SDDS
    QSKIP("SDDS support is not compiled in");
#else
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    auto model = striptool::makeDefaultModel();
    striptool::CurveSamples samples;
    const auto path = std::filesystem::u8path(directory.filePath(QStringLiteral("empty.sdds")).toStdString());
    for (int mode = 0; mode < 3; ++mode) {
      if (mode > 0) {
        model.curves[0].nameSet = true;
        model.curves[0].name = "limits";
      }
      if (mode == 2) samples[0] = {{std::chrono::system_clock::time_point::min(), -1},
                                    {std::chrono::system_clock::time_point::max(), 1}};
      std::string error;
      QVERIFY2(striptool::ExportService::writeSddsFile(path, model, samples, &error), error.c_str());
      SDDS_DATASET reader{};
      auto filename = path.string();
      QVERIFY(SDDS_InitializeInput(&reader, filename.data()));
      const auto cleanup = qScopeGuard([&] { SDDS_Terminate(&reader); });
      QCOMPARE(reader.layout.n_columns, int32_t{mode == 0 ? 1 : 2});
      QVERIFY(SDDS_ReadPage(&reader) > 0);
      QCOMPARE(SDDS_CountRowsOfInterest(&reader), decltype(SDDS_CountRowsOfInterest(&reader)){mode == 2 ? 2 : 0});
      if (mode == 2) {
        std::string name = "Time";
        double* time = SDDS_GetColumnInDoubles(&reader, name.data());
        const auto release = qScopeGuard([&] { std::free(time); });
        QVERIFY(time);
        QCOMPARE(time[0], std::chrono::duration<double>(std::chrono::system_clock::time_point::min().time_since_epoch()).count());
        QCOMPARE(time[1], std::chrono::duration<double>(std::chrono::system_clock::time_point::max().time_since_epoch()).count());
      }
    }
#endif
  }
  void sddsExportRejectsInvalidNamesAndDestinations() {
#ifndef STRIPTOOL_HAVE_SDDS
    QSKIP("SDDS support is not compiled in");
#else
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    auto model = striptool::makeDefaultModel();
    model.curves[0].nameSet = true;
    model.curves[1].nameSet = true;
    model.curves[1].name = "duplicate";
    striptool::CurveSamples samples;
    const auto path = std::filesystem::u8path(directory.filePath(QStringLiteral("preserved.sdds")).toStdString());
    { std::ofstream existing(path); existing << "keep existing data"; }
    for (const auto& name : {"duplicate", "Time", "invalid name", ""}) {
      model.curves[0].name = name;
      std::string error;
      QVERIFY(!striptool::ExportService::writeSddsFile(path, model, samples, &error));
      QVERIFY(!error.empty());
      std::ifstream existing(path);
      QCOMPARE(std::string(std::istreambuf_iterator<char>{existing}, {}), std::string("keep existing data"));
    }
    model.curves[0].name = "valid";
    std::string error;
    const auto missing = path.parent_path() / "missing" / "output.sdds";
    QVERIFY(!striptool::ExportService::writeSddsFile(missing, model, samples, &error));
    QVERIFY(!error.empty());
#endif
  }
  void mainWindowExportsVisibleSddsSamples() {
#ifndef STRIPTOOL_HAVE_SDDS
    QSKIP("SDDS support is not compiled in");
#else
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    auto model = striptool::makeDefaultModel();
    model.curves[0].nameSet = true;
    model.curves[0].name = "visible:test";
    striptool::MainWindow window(model);
    const auto epoch = std::chrono::system_clock::from_time_t(1000);
    window.plotWidget()->setCurveSamples(0,
        {{epoch - std::chrono::seconds(1), 99}, {epoch, 1},
         {epoch + std::chrono::seconds(1), 2},
         {epoch + std::chrono::seconds(2), 9, 0, 0, false},
         {epoch + std::chrono::seconds(3), 99}});
    window.plotWidget()->setVisibleTimeRange({epoch, epoch + std::chrono::seconds(2)});
    const QString path = directory.filePath(QStringLiteral("\u6e2c\u5b9a-\u00e9.sdds"));
    QString error;
    QVERIFY2(window.exportData(path, striptool::ExportFormat::Sdds, &error), qPrintable(error));
    // The SDDS reader also uses narrow filenames; copy to an ASCII basename
    // so this test checks Unicode destinations even with the Windows CRT.
    const QString readerPath = directory.filePath(QStringLiteral("read.sdds"));
    QVERIFY(QFile::copy(path, readerPath));
    SDDS_DATASET reader{};
    auto filename = readerPath.toLocal8Bit();
    QVERIFY(SDDS_InitializeInput(&reader, filename.data()));
    const auto cleanup = qScopeGuard([&] { SDDS_Terminate(&reader); });
    QVERIFY(SDDS_ReadPage(&reader) > 0);
    QCOMPARE(SDDS_CountRowsOfInterest(&reader), decltype(SDDS_CountRowsOfInterest(&reader)){3});
    std::string name = "visible:test";
    double* values = SDDS_GetColumnInDoubles(&reader, name.data());
    const auto release = qScopeGuard([&] { std::free(values); });
    QVERIFY(values);
    QCOMPARE(values[0], 1.0);
    QCOMPARE(values[1], 2.0);
    QVERIFY(std::isnan(values[2]));
#endif
  }
  void noHistoryProviderReportsFailureAndCancellation() {
    striptool::NoHistoryProvider provider;
    QSignalSpy failed(&provider, &striptool::HistoryProvider::requestFailed);
    QSignalSpy cancelled(&provider, &striptool::HistoryProvider::requestCancelled);
    const auto now = std::chrono::system_clock::now();
    const auto request = provider.request(QStringLiteral("test:pv"),
                                          {now - std::chrono::hours(1), now});
    QVERIFY(failed.wait());
    QCOMPARE(failed.at(0).at(0).toULongLong(), request);
    const auto cancelledRequest = provider.request(QStringLiteral("test:pv"),
                                                   {now, now});
    provider.cancel(cancelledRequest);
    QTRY_COMPARE(cancelled.count(), 1);
    QCOMPARE(cancelled.at(0).at(0).toULongLong(), cancelledRequest);
    QCOMPARE(failed.count(), 1);
  }
  void testHistoryProviderReturnsSelectedOwnedSamples() {
    striptool::TestHistoryProvider provider;
    const auto start = std::chrono::system_clock::from_time_t(1000);
    provider.setSamples(QStringLiteral("test:history"),
                        {{start, 1.0, 0, 0},
                         {start + std::chrono::seconds(10), 2.0, 0, 0},
                         {start + std::chrono::seconds(20), 3.0, 0, 0}});
    QSignalSpy results(&provider, &striptool::HistoryProvider::resultReady);
    const auto id = provider.request(QStringLiteral("test:history"),
                                     {start + std::chrono::seconds(5),
                                      start + std::chrono::seconds(15)});
    QVERIFY(results.wait());
    QCOMPARE(results.at(0).at(0).toULongLong(), id);
    const auto samples = qvariant_cast<std::vector<striptool::Sample>>(
        results.at(0).at(2));
    QCOMPARE(samples.size(), std::size_t{1});
    QCOMPARE(samples.front().value, 2.0);
  }
  void archiverHistoryProviderRetrievesNativeJson() {
    QCOMPARE(striptool::ArchiverHistoryProvider::defaultRetrievalRoot(),
             QStringLiteral("http://asddtn03.aps4.anl.gov:17668/retrieval"));
    const QByteArray response = R"([{"meta":{"name":"test:archive"},"data":[{"secs":1001,"nanos":0,"val":2.5},{"secs":1000,"nanos":123456789,"val":1.25,"status":4,"severity":2},{"secs":1002,"nanos":0,"val":[1,2]},{"secs":1003,"nanos":1000000000,"val":3.5}]}])";
    QString error;
    const auto samples = striptool::parseArchiverJson(response, &error);
    QVERIFY2(error.isEmpty(), qPrintable(error));
    QCOMPARE(samples.size(), std::size_t{2});
    QCOMPARE(samples[0].value, 1.25);
    QCOMPARE(samples[0].status, std::uint16_t{4});
    QCOMPARE(samples[0].severity, std::uint16_t{2});
    QCOMPARE(std::chrono::duration_cast<std::chrono::nanoseconds>(
                 samples[0].timestamp.time_since_epoch()).count(),
             std::chrono::duration_cast<std::chrono::nanoseconds>(
                 std::chrono::duration_cast<std::chrono::system_clock::duration>(
                     std::chrono::seconds(1000) +
                     std::chrono::nanoseconds(123456789))).count());
    QCOMPARE(samples[1].timestamp,
             std::chrono::system_clock::time_point{std::chrono::seconds(1001)});
    QCOMPARE(samples[1].status, std::uint16_t{0});
    QCOMPARE(samples[1].severity, std::uint16_t{0});
    const auto invalid = striptool::parseArchiverJson(QByteArrayLiteral("{}"), &error);
    QVERIFY(invalid.empty());
    QVERIFY(!error.isEmpty());

    {
      // Restore the caller's URL: unsetting it would send later tests'
      // archive requests to the operational default.
      const bool wasSet = qEnvironmentVariableIsSet("QTSTRIPTOOL_ARCHIVER_URL");
      const QByteArray original = qgetenv("QTSTRIPTOOL_ARCHIVER_URL");
      const auto restore = qScopeGuard([&] {
        if (wasSet) qputenv("QTSTRIPTOOL_ARCHIVER_URL", original);
        else qunsetenv("QTSTRIPTOOL_ARCHIVER_URL");
      });
      qputenv("QTSTRIPTOOL_ARCHIVER_URL", QByteArrayLiteral("http://example.invalid/archive/"));
      QCOMPARE(striptool::ArchiverHistoryProvider::configuredRetrievalRoot(),
               QStringLiteral("http://example.invalid/archive/"));
    }

    const auto start = std::chrono::system_clock::time_point{
        std::chrono::milliseconds(946684800123)};
    const auto url = striptool::ArchiverHistoryProvider::requestUrl(
        QStringLiteral("http://archive.example/retrieval/"),
        QStringLiteral("test:pv name"),
        {start, start + std::chrono::seconds(10001)});
    QCOMPARE(url.path(), QStringLiteral("/retrieval/data/getData.json"));
    const QUrlQuery query(url);
    QCOMPARE(QUrl::fromPercentEncoding(
                 query.queryItemValue(QStringLiteral("pv"), QUrl::FullyEncoded).toLatin1()),
             QStringLiteral("lastSample_2(test:pv name)"));
    QCOMPARE(query.queryItemValue(QStringLiteral("from")),
             QStringLiteral("2000-01-01T00:00:00.123Z"));
    QCOMPARE(query.queryItemValue(QStringLiteral("to")),
             QStringLiteral("2000-01-01T02:46:41.123Z"));
    QCOMPARE(query.queryItemValue(QStringLiteral("donotchunk")),
             QStringLiteral("true"));
    QCOMPARE(striptool::ArchiverHistoryProvider::requestUrl(
                 QStringLiteral("http://archive.example/retrieval/data/getData.json"),
                 QStringLiteral("test:pv"),
                 {start, start + std::chrono::seconds(1)}).path(),
             QStringLiteral("/retrieval/data/getData.json"));
  }
  void configurationReportsCloseFailures() {
    if (!QFileInfo::exists(QStringLiteral("/dev/full")))
      QSKIP("/dev/full is unavailable");
    std::string error;
    QVERIFY(!striptool::writeConfigurationFile(
        "/dev/full", striptool::makeDefaultModel(), &error));
    QVERIFY(error.find("unable to write") != std::string::npos);
  }
  void exportsPreEpochTimestamps() {
    auto model = striptool::makeDefaultModel();
    model.curves[0].nameSet = true;
    striptool::CurveSamples samples;
    for (const int milliseconds : {-1001, -1, 0, 1, 1001})
      samples[0].push_back({std::chrono::system_clock::time_point{
                               std::chrono::milliseconds(milliseconds)}, 1.0});
    std::ostringstream text, csv;
    QVERIFY(striptool::ExportService::writeText(text, model, samples));
    QVERIFY(striptool::ExportService::writeCsv(csv, model, samples));
    for (const auto* timestamp : {"1969-12-31T23:59:58.999Z",
                                 "1969-12-31T23:59:59.999Z",
                                 "1970-01-01T00:00:00.000Z",
                                 "1970-01-01T00:00:00.001Z",
                                 "1970-01-01T00:00:01.001Z"}) {
      QVERIFY(text.str().find(timestamp) != std::string::npos);
      QVERIFY(csv.str().find(timestamp) != std::string::npos);
    }
  }
  void exportsClockMinimumWithoutOverflow() {
    auto model = striptool::makeDefaultModel();
    model.curves[0].nameSet = true;
    striptool::CurveSamples samples;
    for (const auto time : {std::chrono::system_clock::time_point::min(),
                            std::chrono::system_clock::time_point::max()})
      samples[0].push_back({time, 1.0});
    std::ostringstream text, csv;
    QVERIFY(striptool::ExportService::writeText(text, model, samples));
    QVERIFY(striptool::ExportService::writeCsv(csv, model, samples));
    const QRegularExpression timestamp(QStringLiteral(
        "-?\\d{4,}-\\d{2}-\\d{2}T\\d{2}:\\d{2}:\\d{2}\\.\\d{3}Z"));
    QVERIFY(timestamp.match(QString::fromStdString(text.str())).hasMatch());
    QVERIFY(timestamp.match(QString::fromStdString(csv.str())).hasMatch());
    for (const auto& sample : samples[0]) {
      const auto milliseconds = std::chrono::floor<std::chrono::milliseconds>(
          sample.timestamp.time_since_epoch()).count();
      // POSIX gmtime numbers years astronomically (with a year 0) and Qt does
      // not, so Qt is a cross-check only from year 1 on; earlier dates (the
      // microsecond clock minimum on macOS) rely on the pattern above. The C
      // locale keeps Qt's digits ASCII in every system locale.
      const auto utc = QDateTime::fromMSecsSinceEpoch(milliseconds, QTimeZone::utc());
      if (utc.date().year() < 1) continue;
      const auto expected = QLocale::c().toString(
          utc, QStringLiteral("yyyy-MM-dd'T'HH:mm:ss.zzz'Z'")).toStdString();
      QVERIFY(!expected.empty());
      QVERIFY(text.str().find(expected) != std::string::npos);
      QVERIFY(csv.str().find(expected) != std::string::npos);
    }
    // Fixed limits of a nanosecond clock, independent of the Qt formatter
    // that the Windows exporter itself uses.
    if constexpr (std::is_same_v<std::chrono::system_clock::period, std::nano>) {
      for (const auto* expected : {"1677-09-21T00:12:43.145Z",
                                   "2262-04-11T23:47:16.854Z"}) {
        QVERIFY(text.str().find(expected) != std::string::npos);
        QVERIFY(csv.str().find(expected) != std::string::npos);
      }
    }
  }
  void exportsGapSamplesAsInvalidNan() {
    // A disconnect, CA error or lost-update marker is a non-plotable sample
    // whose stored fields are 0.0/0/0. Export marks it as nan with INVALID
    // severity instead of dropping it or writing the stored zero.
    auto model = striptool::makeDefaultModel();
    model.curves[0].name = "gap:test";
    model.curves[0].nameSet = true;
    const auto base = std::chrono::system_clock::from_time_t(1000);
    striptool::CurveSamples samples;
    samples[0] = {{base, 1.0, 0, 0},
                  {base + std::chrono::seconds(1), 0.0, 0, 0, false},
                  {base + std::chrono::seconds(2), 2.0, 0, 0}};
    std::ostringstream text, csv;
    QVERIFY(striptool::ExportService::writeText(text, model, samples));
    QVERIFY(striptool::ExportService::writeCsv(csv, model, samples));
    QCOMPARE(QString::fromStdString(text.str()),
             QStringLiteral("# Qt StripTool data dump\n"
                            "# timestamp curve value status severity\n"
                            "1970-01-01T00:16:40.000Z gap:test 1 0 0\n"
                            "1970-01-01T00:16:41.000Z gap:test nan 0 3\n"
                            "1970-01-01T00:16:42.000Z gap:test 2 0 0\n"));
    QCOMPARE(QString::fromStdString(csv.str()),
             QStringLiteral("timestamp,curve,value,status,severity\n"
                            "\"1970-01-01T00:16:40.000Z\",\"gap:test\",1,0,0\n"
                            "\"1970-01-01T00:16:41.000Z\",\"gap:test\",nan,0,3\n"
                            "\"1970-01-01T00:16:42.000Z\",\"gap:test\",2,0,0\n"));
  }
  void mainWindowExportEndsWithTrailingGap() {
    // A PV that is still disconnected at export time ends on its gap marker,
    // not on the stale value held from before the outage.
    QTemporaryDir temporary;
    QVERIFY(temporary.isValid());
    auto model = striptool::makeDefaultModel();
    model.curves[0].name = "trailing:gap";
    model.curves[0].nameSet = true;
    striptool::MainWindow window(model);
    const auto base = std::chrono::system_clock::from_time_t(1000);
    window.plotWidget()->setCurveSamples(0,
        {{base, 1.0, 0, 0}, {base + std::chrono::seconds(10), 2.0, 0, 0},
         {base + std::chrono::seconds(20), 0.0, 0, 0, false}});
    window.plotWidget()->setVisibleTimeRange({base, base + std::chrono::seconds(30)});
    for (const bool csv : {false, true}) {
      const QString path = temporary.filePath(csv ? QStringLiteral("gap.csv")
                                                  : QStringLiteral("gap.txt"));
      QString error;
      QVERIFY2(window.exportData(path, csv ? striptool::ExportFormat::Csv : striptool::ExportFormat::Text, &error), qPrintable(error));
      std::ifstream input(path.toStdString());
      const std::string content((std::istreambuf_iterator<char>(input)),
                                std::istreambuf_iterator<char>());
      const std::string last = csv
          ? "\"1970-01-01T00:17:00.000Z\",\"trailing:gap\",nan,0,3\n"
          : "1970-01-01T00:17:00.000Z trailing:gap nan 0 3\n";
      QCOMPARE(static_cast<int>(std::count(content.begin(), content.end(), '\n')),
               csv ? 4 : 5);
      QVERIFY2(content.size() >= last.size() &&
                   content.compare(content.size() - last.size(), last.size(), last) == 0,
               content.c_str());
    }
  }
  void archiverRejectsOutOfRangeTimestamps() {
    const QByteArray response = R"([{"data":[
      {"secs":9223372037,"nanos":0,"val":1},
      {"secs":-9223372037,"nanos":0,"val":2},
      {"secs":1e100,"nanos":0,"val":3},
      {"secs":1.5,"nanos":0,"val":4},
      {"secs":1,"nanos":0.5,"val":5},
      {"secs":9223372036,"nanos":854775808,"val":6},
      {"secs":-9223372037,"nanos":145224191,"val":7},
      {"secs":9223372036,"nanos":854775807,"val":8},
      {"secs":-9223372037,"nanos":145224192,"val":9},
      {"secs":-1,"nanos":999999999,"val":10}
    ]}])";
    QString error;
    const auto samples = striptool::parseArchiverJson(response, &error);
    QVERIFY2(error.isEmpty(), qPrintable(error));
    QCOMPARE(samples.size(), std::size_t(3));
    QCOMPARE(samples[0].value, 9.0);
    QCOMPARE(samples[0].timestamp.time_since_epoch(),
             std::chrono::duration_cast<std::chrono::system_clock::duration>(
                 std::chrono::nanoseconds::min()));
    QCOMPARE(samples[1].value, 10.0);
    QCOMPARE(samples[1].timestamp.time_since_epoch(),
             std::chrono::duration_cast<std::chrono::system_clock::duration>(
                 std::chrono::nanoseconds(-1)));
    QCOMPARE(samples[2].value, 8.0);
    QCOMPARE(samples[2].timestamp.time_since_epoch(),
             std::chrono::duration_cast<std::chrono::system_clock::duration>(
                 std::chrono::nanoseconds::max()));
  }
  void traceSelectionHandlesClockLimits() {
    using Clock = std::chrono::system_clock;
    const auto maximum = Clock::time_point::max();
    const auto minimum = Clock::time_point::min();
    for (const auto origin : {maximum - Clock::duration(100), minimum}) {
      const std::vector<striptool::Sample> samples{
          {origin, 1.0}, {origin + Clock::duration(99), 2.0}};
      const auto selected = striptool::selectTraceSamples(
          samples, origin, origin + Clock::duration(100), Clock::duration(90));
      QCOMPARE(selected.size(), samples.size());
      QCOMPARE(selected.front().timestamp, samples.front().timestamp);
      QCOMPARE(selected.back().timestamp, samples.back().timestamp);
    }
  }
  void largeFiniteSpanKeepsIntermediateTicksFinite() {
    auto model = striptool::makeDefaultModel();
    model.curves[0].nameSet = true;
    model.curves[0].minimum = 0;
    model.curves[0].maximum = std::numeric_limits<double>::max();
    striptool::PlotWidget plot;
    plot.setModel(model);
    const auto labels = plot.yAxisLabels(0, 5);
    QCOMPARE(labels.size(), 6);
    for (const auto& label : labels)
      QVERIFY2(!label.contains(QStringLiteral("inf"), Qt::CaseInsensitive), qPrintable(label));
    QCOMPARE(labels.last(), QStringLiteral("0"));
  }
  void extremeFiniteSamplesKeepRangesAndLabelsFinite() {
    auto model = striptool::makeDefaultModel();
    model.curves[0].nameSet = true;
    striptool::PlotWidget plot;
    plot.resize(960, 600);
    plot.setModel(model);
    const auto now = std::chrono::system_clock::now();
    for (const double value : {std::numeric_limits<double>::max(),
                               std::numeric_limits<double>::lowest()}) {
      plot.setCurveSamples(0, {{now, value}});
      const auto range = plot.valueRange(0);
      QVERIFY(std::isfinite(range.minimum) && std::isfinite(range.maximum));
      QVERIFY(range.minimum < range.maximum);
      QVERIFY(range.minimum <= value && range.maximum >= value);
      const auto labels = plot.yAxisLabels(0);
      QCOMPARE(labels.size(), 6);
      for (int i = 1; i < labels.size(); ++i) QVERIFY(labels[i] != labels[i - 1]);
    }
    plot.setCurveSamples(0, {{now - std::chrono::seconds(1),
                              std::numeric_limits<double>::lowest()},
                             {now, std::numeric_limits<double>::max()}});
    const auto labels = plot.yAxisLabels(0);
    for (int i = 0; i < labels.size(); ++i) {
      QVERIFY(!labels[i].contains(QStringLiteral("nan"), Qt::CaseInsensitive));
      QVERIFY(!labels[i].contains(QStringLiteral("inf"), Qt::CaseInsensitive));
      if (i) QVERIFY(labels[i] != labels[i - 1]);
    }
    QImage image(plot.size(), QImage::Format_ARGB32_Premultiplied);
    plot.render(&image);
  }
  void subnormalConstantCurvesKeepValidRangesAndLabels() {
    // Five percent of the nine smallest subnormal magnitudes rounds to zero.
    // A constant trace there still needs a non-empty automatic range, a full
    // set of tick labels and a drawn trace, as the axis curve or another one.
    const auto base = std::chrono::system_clock::from_time_t(1000);
    for (const int multiple : {1, 4, 9}) {
      const double value = multiple * std::numeric_limits<double>::denorm_min();
      for (const std::size_t tiny : {std::size_t(0), std::size_t(1)}) {
        const QString context = QStringLiteral("%1 x denorm_min on curve %2")
                                    .arg(multiple).arg(tiny);
        auto model = striptool::makeDefaultModel();
        model.colors.background = {65535, 65535, 65535, 65535};
        model.colors.curves[0] = {0, 0, 65535, 65535};
        model.colors.curves[tiny] = {0, 65535, 0, 65535};
        model.graph.lineWidth = 3;
        model.curves[0].nameSet = true;
        model.curves[tiny].nameSet = true;
        striptool::PlotWidget plot;
        plot.resize(800, 500);
        plot.setModel(model);
        std::vector<striptool::Sample> constant;
        std::vector<striptool::Sample> ramp;
        for (int second = -10; second <= 10; ++second) {
          constant.push_back({base + std::chrono::seconds(second), value, 0, 0});
          ramp.push_back({base + std::chrono::seconds(second), double(second), 0, 0});
        }
        if (tiny) plot.setCurveSamples(0, ramp);
        plot.setCurveSamples(tiny, constant);
        plot.setVisibleTimeRange({base - std::chrono::seconds(10),
                                  base + std::chrono::seconds(10)});
        QVERIFY(plot.autoScaleEnabled());

        const auto range = plot.valueRange(tiny);
        QVERIFY2(std::isfinite(range.minimum) && std::isfinite(range.maximum),
                 qPrintable(context));
        QVERIFY2(range.minimum < value && value < range.maximum, qPrintable(context));
        const int divisions = plot.valueAxisDivisions();
        QCOMPARE(plot.yAxisLabels(tiny, divisions).size(), divisions + 1);
        QCOMPARE(plot.yAxisLabels(0, divisions).size(), divisions + 1);

        QImage image(plot.size(), QImage::Format_ARGB32_Premultiplied);
        image.fill(Qt::white);
        plot.render(&image);
        int left = -1;
        int right = -1;
        int top = -1;
        int bottom = -1;
        for (int x = 0; x < plot.width(); ++x)
          if (plot.isInPlot(QPoint(x, plot.height() / 2))) {
            if (left < 0) left = x;
            right = x;
          }
        for (int y = 0; y < plot.height(); ++y)
          if (plot.isInPlot(QPoint((left + right) / 2, y))) {
            if (top < 0) top = y;
            bottom = y;
          }
        QVERIFY(left >= 0 && top >= 0);
        int greenPixels = 0;
        for (int y = top; y <= bottom; ++y)
          for (int x = left; x <= right; ++x) {
            const QColor pixel = image.pixelColor(x, y);
            if (pixel.green() > 150 && pixel.red() < 100 && pixel.blue() < 100)
              ++greenPixels;
          }
        QVERIFY2(greenPixels > (right - left) / 2, qPrintable(context));
      }
    }
  }
  void activeHistoryRequestCanBeDestroyedSafely() {
    auto provider = std::make_unique<striptool::TestHistoryProvider>();
    const auto now = std::chrono::system_clock::now();
    provider->setSamples(QStringLiteral("shutdown:test"), {{now, 1.0, 0, 0}});
    provider->request(QStringLiteral("shutdown:test"), {now, now});
    provider.reset();
    QApplication::processEvents();
  }
  void historyDialogRoundTripsRange() {
    striptool::HistoryDialog dialog;
    QVERIFY(dialog.findChild<QDateTimeEdit*>(QStringLiteral("historyFrom")));
    QVERIFY(dialog.findChild<QDateTimeEdit*>(QStringLiteral("historyTo")));
    const auto start = std::chrono::system_clock::from_time_t(1000);
    const auto end = std::chrono::system_clock::from_time_t(2000);
    dialog.setRange({start, end});
    QCOMPARE(dialog.selectedRange().start, start);
    QCOMPARE(dialog.selectedRange().end, end);
  }
  void emptyHistoricalRangeIsRejectedBeforeCancellingBackfill() {
    // From equal to To selects no time. It gets the same single warning as a
    // reversed range, sends nothing to the Archiver and leaves the pending
    // automatic backfill running.
    striptool::MainWindow window;
    auto provider = std::make_unique<RecordingHistoryProvider>();
    auto* recording = provider.get();
    window.setHistoryProvider(std::move(provider));
    window.startAcquisition();
    auto* controls = window.controlsWindow();
    controls->findChild<QLineEdit*>(QStringLiteral("pvEntry"))
        ->setText(QStringLiteral("test:empty-history-range"));
    controls->findChild<QPushButton*>(QStringLiteral("connectButton"))->click();
    QCOMPARE(recording->requests.size(), std::size_t{1});
    auto* history = window.findChild<QAction*>(QStringLiteral("historyAction"));
    QVERIFY(history);
    const QDateTime to = QDateTime::fromSecsSinceEpoch(QDateTime::currentSecsSinceEpoch() - 600);
    for (const QDateTime& from : {to, to.addSecs(1)}) {
      QStringList boxes;
      QTimer answer;
      connect(&answer, &QTimer::timeout, [&] {
        QWidget* modal = QApplication::activeModalWidget();
        if (auto* dialog = qobject_cast<striptool::HistoryDialog*>(modal)) {
          dialog->findChild<QDateTimeEdit*>(QStringLiteral("historyFrom"))->setDateTime(from);
          dialog->findChild<QDateTimeEdit*>(QStringLiteral("historyTo"))->setDateTime(to);
          dialog->accept();
        } else if (auto* box = qobject_cast<QMessageBox*>(modal)) {
          boxes << box->windowTitle() + QStringLiteral(": ") + box->text();
          box->accept();
        }
      });
      answer.start(10);
      history->trigger();
      QTest::qWait(100);
      answer.stop();
      QCOMPARE(boxes, QStringList{QStringLiteral(
                          "Invalid Range: The From time must precede the To time.")});
      QCOMPARE(recording->requests.size(), std::size_t{1});
      QVERIFY(recording->cancelled.empty());
    }
  }
  void savingUntitledConfigurationKeepsApplicationWindowTitle() {
    // An untitled graph window is named after the application alone, before
    // and after a save; a titled one is "<title> — Qt StripTool".
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString path = directory.filePath(QStringLiteral("untitled.stp"));
    striptool::MainWindow window;
    QVERIFY(window.model().title.empty());
    QString error;
    QVERIFY2(window.saveConfiguration(path, &error), qPrintable(error));
    QCOMPARE(window.windowTitle(), striptool::applicationName());
    QVERIFY2(window.openConfiguration(path, &error), qPrintable(error));
    QCOMPARE(window.windowTitle(), striptool::applicationName());
    auto model = striptool::makeDefaultModel();
    model.title = "Beam";
    striptool::MainWindow titled(model);
    QVERIFY2(titled.saveConfiguration(directory.filePath(QStringLiteral("titled.stp")), &error),
             qPrintable(error));
    QCOMPARE(titled.windowTitle(),
             QStringLiteral("Beam — ") + striptool::applicationName());
  }
  void extremeZoomPanAndDatesKeepTimeRangesValid() {
    // Nanosecond time points overflow about 292 years from 1970.
    striptool::PlotWidget plot;
    plot.resize(900, 600);
    for (int i = 0; i < 40; ++i) {
      plot.zoom(2.0);
      QVERIFY(plot.visibleTimeRange().start < plot.visibleTimeRange().end);
    }
    for (const double step : {-0.5, 0.5}) {
      for (int i = 0; i < 40; ++i) {
        plot.pan(step);
        QVERIFY(plot.visibleTimeRange().start < plot.visibleTimeRange().end);
      }
    }
    striptool::HistoryDialog dialog;
    dialog.findChild<QDateTimeEdit*>(QStringLiteral("historyFrom"))
        ->setDateTime(QDateTime(QDate(2599, 12, 31), QTime(0, 0)));
    dialog.findChild<QDateTimeEdit*>(QStringLiteral("historyTo"))
        ->setDateTime(QDateTime(QDate(2600, 1, 1), QTime(0, 0)));
    const auto range = dialog.selectedRange();
    QVERIFY(range.start <= range.end);
    QVERIFY(range.end <= std::chrono::system_clock::from_time_t(4102444800));
    QVERIFY(range.end > std::chrono::system_clock::from_time_t(4000000000));
  }
  void mainWindowFileExportAndSnapshotEntryPointsWork() {
    QTemporaryDir root;
    QVERIFY(root.isValid());
    striptool::MainWindow window;
    window.resize(640, 480);
    window.show();
    QString error;
    QVERIFY2(window.saveConfiguration(root.filePath(QStringLiteral("saved.stp")),
                                      &error), qPrintable(error));
    QVERIFY2(window.openConfiguration(root.filePath(QStringLiteral("saved.stp")),
                                      &error), qPrintable(error));
    QVERIFY2(window.exportData(root.filePath(QStringLiteral("data.csv")), striptool::ExportFormat::Csv,
                               &error), qPrintable(error));
    QVERIFY2(window.saveSnapshot(root.filePath(QStringLiteral("plot.png")),
                                 &error), qPrintable(error));
    QVERIFY2(window.saveSnapshot(root.filePath(QStringLiteral("plot-default")),
                                 &error), qPrintable(error));
    QVERIFY2(window.saveSnapshot(root.filePath(QStringLiteral("plot-jpeg")),
                                 QStringLiteral("jpg"), &error), qPrintable(error));
    QVERIFY(QFileInfo(root.filePath(QStringLiteral("data.csv"))).size() > 0);
    QVERIFY(QFileInfo(root.filePath(QStringLiteral("plot.png"))).size() > 0);
    QVERIFY(QFileInfo(root.filePath(QStringLiteral("plot-default.png"))).size() > 0);
    QVERIFY(QFileInfo(root.filePath(QStringLiteral("plot-jpeg.jpg"))).size() > 0);
  }
  void printPreviewHasUsefulInitialGeometry() {
    striptool::MainWindow window;
    window.resize(900, 620);
    window.show();
    bool inspected = false;
    QSize dialogSize;
    QSize previewSize;
    qreal zoomFactor = 0.0;
    bool imageGrabbed = false;
    bool imageSaved = true;
    const QString output = qEnvironmentVariable("QTSTRIPTOOL_VISUAL_OUTPUT");
    QTimer::singleShot(100, [&] {
      for (QWidget* topLevel : QApplication::topLevelWidgets()) {
        auto* preview = qobject_cast<QPrintPreviewDialog*>(topLevel);
        if (!preview) continue;
        auto* widget = preview->findChild<QPrintPreviewWidget*>();
        if (widget) {
          dialogSize = preview->size();
          previewSize = widget->size();
          zoomFactor = widget->zoomFactor();
          const QPixmap image = preview->grab();
          imageGrabbed = !image.isNull();
          if (!output.isEmpty()) {
            const auto directory = std::filesystem::path(output.toStdString()).parent_path();
            imageSaved = image.save(QString::fromStdString((directory / "print-preview.png").string()));
          }
          inspected = true;
        }
        preview->reject();
        break;
      }
    });
    window.findChild<QAction*>(QStringLiteral("printPreviewAction"))->trigger();
    QVERIFY(inspected);
    qInfo() << "print preview geometry" << dialogSize
            << "preview geometry" << previewSize << "zoom" << zoomFactor;
    QVERIFY(dialogSize.width() >= 800);
    QVERIFY(dialogSize.height() >= 600);
    QVERIFY(previewSize.height() >= 500);
    QVERIFY(zoomFactor >= 0.25);
    QVERIFY(imageGrabbed);
    QVERIFY(imageSaved);
  }
  void unicodeFilePathsRoundTrip() {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString folder = directory.filePath(QStringLiteral("\u6e2c\u5b9a-\u00e9"));
    QVERIFY(QDir().mkpath(folder));
    const QString path = folder + QStringLiteral("/\u6e2c\u5b9a.stp");
    striptool::MainWindow window;
    QString error;
    QVERIFY2(window.saveConfiguration(path, &error), qPrintable(error));
    QVERIFY(QFileInfo::exists(path));
    QCOMPARE(window.model().filename, path.toStdString());
    QVERIFY2(window.openConfiguration(path, &error), qPrintable(error));
    QCOMPARE(window.model().filename, path.toStdString());
    const auto nativePath = std::filesystem::u8path(path.toStdString());
    QCOMPARE(striptool::findStartupConfiguration(
                 QFileInfo(path).fileName().toStdString(),
                 std::filesystem::u8path(folder.toStdString()), {}), nativePath);
    QCOMPARE(striptool::findConfigurationFile(
                 nativePath.filename(), std::filesystem::path{}, folder.toStdString()), nativePath);
    for (const bool csv : {false, true}) {
      const auto output = folder + (csv ? QStringLiteral("/\u6e2c\u5b9a.csv")
                                        : QStringLiteral("/\u6e2c\u5b9a.txt"));
      QVERIFY2(window.exportData(output, csv ? striptool::ExportFormat::Csv : striptool::ExportFormat::Text, &error), qPrintable(error));
      QVERIFY(QFileInfo::exists(output));
    }
  }
  void mainWindowExportsOnlyVisibleSamples() {
    QTemporaryDir temporary;
    QVERIFY(temporary.isValid());
    auto model = striptool::makeDefaultModel();
    model.curves[0].name = "visible:test";
    model.curves[0].nameSet = true;
    striptool::MainWindow window(model);
    const auto base = std::chrono::system_clock::from_time_t(1000);
    window.plotWidget()->setCurveSamples(0,
        {{base, 1.0, 0, 0}, {base + std::chrono::seconds(10), 2.0, 0, 0},
         {base + std::chrono::seconds(20), 3.0, 0, 0}});
    window.plotWidget()->setVisibleTimeRange(
        {base + std::chrono::seconds(5), base + std::chrono::seconds(15)});
    const QString path = temporary.filePath(QStringLiteral("visible.csv"));
    QVERIFY(window.exportData(path, striptool::ExportFormat::Csv));
    std::ifstream input(path.toStdString());
    const std::string content((std::istreambuf_iterator<char>(input)),
                              std::istreambuf_iterator<char>());
    QVERIFY(content.find(",2,") != std::string::npos);
    QVERIFY(content.find(",1,") == std::string::npos);
    QVERIFY(content.find(",3,") == std::string::npos);
  }
  void iconResourceIsEmbedded() {
    QVERIFY(!QIcon(QStringLiteral(":/icons/qtstriptool.svg")).isNull());
  }
  void defaultsAreToolkitNeutral() {
    const auto model = striptool::makeDefaultModel();
    QCOMPARE(model.timing.timespanSeconds, 300U);
    QCOMPARE(model.timing.numberOfSamples, 7200);
    QCOMPARE(model.curves.size(), striptool::kMaximumCurves);
    QCOMPARE(QString::fromStdString(model.curves[0].name), QStringLiteral("Curve0"));
    QVERIFY((model.colors.background == striptool::Rgba16{65535, 65535, 65535, 65535}));
    QVERIFY((model.colors.curves[9] == striptool::Rgba16{39578, 52685, 12850, 65535}));
  }
  void commandLineTimingOverridesConfiguration() {
    for (const QStringList& arguments : {
        QStringList{"qtstriptool", "-history=3600", "-sampleCount=7200", "beam.stp"},
        QStringList{"qtstriptool", "--history", "3600", "--sampleCount", "7200", "beam.stp"}}) {
      QCommandLineParser parser;
      striptool::configureCommandLineParser(parser);
      QVERIFY(parser.parse(arguments));
      QCOMPARE(parser.positionalArguments(), QStringList{"beam.stp"});
      auto model = striptool::makeDefaultModel();
      QVERIFY(striptool::readConfigurationFile(fixture("canonical-1.2.stp"), model).success);
      const auto interval = model.timing.sampleIntervalSeconds;
      QVERIFY(striptool::applyCommandLineTiming(parser, model));
      QCOMPARE(model.timing.timespanSeconds, 3600U);
      QCOMPARE(model.timing.numberOfSamples, 7200);
      QCOMPARE(model.timing.sampleIntervalSeconds, interval);
      striptool::MainWindow window(model);
      const auto range = window.plotWidget()->visibleTimeRange();
      QCOMPARE(range.end - range.start, std::chrono::seconds(3600));
      QCOMPARE(window.controlsWindow()->findChild<QSpinBox*>(QStringLiteral("timespanSeconds"))->value(), 3600);
      QCOMPARE(window.controlsWindow()->findChild<QSpinBox*>(QStringLiteral("sampleCount"))->value(), 7200);
    }
  }
  void commandLineRejectsInvalidTiming() {
    for (const QString argument : {"-history=0", "-history=-1", "-history=1.5",
                                   "-history=2147483648", "-history=abc", "-history=",
                                   "-sampleCount=0", "-sampleCount=65537",
                                   "-sampleCount=999999999999999999999999"}) {
      QCommandLineParser parser;
      striptool::configureCommandLineParser(parser);
      QVERIFY(parser.parse({"qtstriptool", argument}));
      auto model = striptool::makeDefaultModel();
      QString error;
      QVERIFY(!striptool::applyCommandLineTiming(parser, model, &error));
      QVERIFY(!error.isEmpty());
      QCOMPARE(model.timing.timespanSeconds, 300U);
      QCOMPARE(model.timing.numberOfSamples, 7200);
    }
  }
  void loadDiagnosticsNameFileLineAndActualFallback() {
#ifdef Q_OS_WIN
    const QString program = QCoreApplication::applicationDirPath() + QStringLiteral("/qtstriptool.exe");
#else
    const QString program = QCoreApplication::applicationDirPath() + QStringLiteral("/qtstriptool");
#endif
    if (!QFileInfo(program).isExecutable()) QSKIP("qtstriptool is not built next to the test program");
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const auto write = [&directory](const QString& name, const QByteArray& content) {
      QFile file(directory.filePath(name));
      return file.open(QIODevice::WriteOnly) && file.write(content) == content.size();
    };
    struct Output {
      QString out;
      QString err;
    };
    const auto run = [&](const QStringList& arguments) {
      QProcess process;
      auto environment = QProcessEnvironment::systemEnvironment();
      environment.insert(QStringLiteral("QT_QPA_PLATFORM"), QStringLiteral("offscreen"));
      environment.insert(QStringLiteral("QTSTRIPTOOL_TEST_EXIT_AFTER_MS"), QStringLiteral("200"));
      environment.insert(QStringLiteral("EPICS_CA_AUTO_ADDR_LIST"), QStringLiteral("NO"));
      environment.insert(QStringLiteral("EPICS_CA_ADDR_LIST"), QStringLiteral("127.0.0.1"));
      environment.insert(QStringLiteral("QTSTRIPTOOL_ARCHIVER_URL"),
                         QStringLiteral("http://127.0.0.1:9/retrieval"));
      environment.insert(QStringLiteral("XDG_CONFIG_HOME"), directory.filePath(QStringLiteral("settings")));
      environment.remove(QStringLiteral("STRIP_FILE_SEARCH_PATH"));
      process.setProcessEnvironment(environment);
      process.setWorkingDirectory(directory.path());
      process.start(program, arguments);
      if (!process.waitForFinished(30000)) {
        process.kill();
        process.waitForFinished();
      }
      return Output{QString::fromUtf8(process.readAllStandardOutput()),
                    QString::fromUtf8(process.readAllStandardError())};
    };

    QVERIFY(write(QStringLiteral("bad.stp"), "StripConfig 1.2\nStrip.Time.Timespan bad\n"));
    auto output = run({QStringLiteral("bad.stp")});
    QVERIFY2(output.err.contains(QStringLiteral(
                 "bad.stp:2: invalid value for Strip.Time.Timespan; using defaults")),
             qPrintable(output.err));
    QVERIFY2(!output.err.contains(QStringLiteral("trying StripTool.stp")), qPrintable(output.err));
    output = run({QStringLiteral("missing.stp")});
    QVERIFY2(output.err.contains(QStringLiteral("cannot find missing.stp; using defaults")),
             qPrintable(output.err));
    QVERIFY2(!output.err.contains(QStringLiteral("trying StripTool.stp")), qPrintable(output.err));
    output = run({QStringLiteral("--version")});
    QVERIFY2(output.out.contains(QStringLiteral("Qt StripTool 1.1.0")), qPrintable(output.out));

    // StripTool.stp is promised only when it is a different, existing file.
    QVERIFY(write(QStringLiteral("StripTool.stp"),
                  "StripConfig 1.2\nStrip.Title fallback\nStrip.Time.NumSamples bad\n"));
    const QString fallbackFailure =
        QStringLiteral("StripTool.stp:3: invalid value for Strip.Time.NumSamples; using defaults");
    output = run({QStringLiteral("bad.stp")});
    QVERIFY2(output.err.contains(QStringLiteral(
                 "bad.stp:2: invalid value for Strip.Time.Timespan; trying StripTool.stp")),
             qPrintable(output.err));
    QVERIFY2(output.err.count(fallbackFailure) == 1, qPrintable(output.err));
    output = run({QStringLiteral("missing.stp")});
    QVERIFY2(output.err.contains(QStringLiteral("cannot find missing.stp; trying StripTool.stp")),
             qPrintable(output.err));
    QVERIFY2(output.err.count(fallbackFailure) == 1, qPrintable(output.err));
    QStringList sameFile{QStringLiteral("StripTool.stp")};
#ifndef Q_OS_WIN
    // A symbolic link to StripTool.stp is the same file, so it is read once.
    if (QFile::link(directory.filePath(QStringLiteral("StripTool.stp")),
                    directory.filePath(QStringLiteral("link.stp"))))
      sameFile << QStringLiteral("link.stp");
#endif
    for (const QString& name : sameFile) {
      output = run({name});
      QVERIFY2(output.err.count(QStringLiteral(":3: invalid value for Strip.Time.NumSamples")) == 1,
               qPrintable(output.err));
      QVERIFY2(output.err.contains(name + QStringLiteral(
                   ":3: invalid value for Strip.Time.NumSamples; using defaults")),
               qPrintable(output.err));
      QVERIFY2(!output.err.contains(QStringLiteral("trying StripTool.stp")), qPrintable(output.err));
    }

    // File > Open reports the same file and line; an open failure names the
    // path only once.
    striptool::MainWindow window;
    QString error;
    const QString bad = directory.filePath(QStringLiteral("bad.stp"));
    QVERIFY(!window.openConfiguration(bad, &error));
    QCOMPARE(error, bad + QStringLiteral(":2: invalid value for Strip.Time.Timespan"));
    const QString missing = directory.filePath(QStringLiteral("missing.stp"));
    QVERIFY(!window.openConfiguration(missing, &error));
    QCOMPARE(error, QStringLiteral("unable to open ") + missing);

    // A legacy limit with a bad number is not reported as a missing CHANNEL.
    auto model = striptool::makeDefaultModel();
    std::istringstream badNumber("CHANNEL a\nMINIMUM x\n");
    auto result = striptool::readConfiguration(badNumber, model);
    QVERIFY(!result.success);
    QCOMPARE(result.diagnostics[0].line, std::size_t{2});
    QCOMPARE(QString::fromStdString(result.diagnostics[0].message), QStringLiteral("invalid MINIMUM"));
    std::istringstream beforeChannel("MAXIMUM 1\nCHANNEL a\n");
    result = striptool::readConfiguration(beforeChannel, model);
    QVERIFY(!result.success);
    QCOMPARE(result.diagnostics[0].line, std::size_t{1});
    QCOMPARE(QString::fromStdString(result.diagnostics[0].message),
             QStringLiteral("curve limit appears before a CHANNEL"));
  }
  void automaticHistoryUsesConfiguredWindow() {
    auto model = striptool::makeDefaultModel();
    model.timing.timespanSeconds = 3600;
    striptool::MainWindow window(model);
    auto provider = std::make_unique<RecordingHistoryProvider>();
    auto* recording = provider.get();
    window.setHistoryProvider(std::move(provider));
    window.startAcquisition();
    window.controlsWindow()->findChild<QLineEdit*>(QStringLiteral("pvEntry"))
        ->setText(QStringLiteral("test:hour-history"));
    window.controlsWindow()->findChild<QPushButton*>(QStringLiteral("connectButton"))->click();
    QCOMPARE(recording->requests.size(), std::size_t{1});
    const auto range = recording->requests.front().range;
    QCOMPARE(range.end - range.start, std::chrono::hours(1));
  }
  void readsCanonicalFixture() {
    auto model = striptool::makeDefaultModel();
    const auto result = striptool::readConfigurationFile(fixture("canonical-1.2.stp"), model);
    QVERIFY2(result.success, result.diagnostics.empty() ? "parse failed" : result.diagnostics[0].message.c_str());
    QVERIFY(!result.legacyFormat);
    QCOMPARE(model.timing.timespanSeconds, 900U);
    QCOMPARE(model.timing.numberOfSamples, 9000);
    QCOMPARE(model.graph.xGrid, striptool::GridMode::All);
    QCOMPARE(model.graph.lineWidth, 3);
    QCOMPARE(QString::fromStdString(model.curves[9].name), QStringLiteral("test:curve:10"));
    QCOMPARE(model.curves[1].scale, striptool::ScaleMode::Log10);
    QVERIFY(!model.curves[2].plotted);
    QCOMPARE(model.curves[9].precision, 20);
    striptool::MainWindow window(model);
    QCOMPARE(window.model().timing.numberOfSamples, 9000);
    QVERIFY(window.windowTitle().contains(QStringLiteral("canonical-1.2.stp")));
  }
  void derivesSamplesWhenOmitted() {
    auto model = striptool::makeDefaultModel();
    const auto result = striptool::readConfigurationFile(fixture("derived-samples-1.2.stp"), model);
    QVERIFY(result.success);
    QCOMPARE(model.timing.numberOfSamples, 2404);
  }
  void readsLegacyFixture() {
    auto model = striptool::makeDefaultModel();
    const auto result = striptool::readConfigurationFile(fixture("legacy-format.stp"), model);
    QVERIFY(result.success);
    QVERIFY(result.legacyFormat);
    QCOMPARE(model.timing.sampleIntervalSeconds, 0.5);
    QCOMPARE(model.timing.refreshIntervalSeconds, 0.5);
    QCOMPARE(model.timing.numberOfSamples, 1200);
    QCOMPARE(QString::fromStdString(model.curves[1].name), QStringLiteral("test:legacy:two"));
    QCOMPARE(model.curves[0].minimum, -5.0);
    QCOMPARE(model.curves[1].maximum, 100.0);
  }
  void preservesUnknownFieldsAcrossRoundTrip() {
    auto model = striptool::makeDefaultModel();
    QVERIFY(striptool::readConfigurationFile(fixture("unknown-fields-1.2.stp"), model).success);
    QCOMPARE(model.unknownFields.size(), std::size_t{4});
    std::ostringstream output;
    QVERIFY(striptool::writeConfiguration(output, model));
    const auto text = output.str();
    QVERIFY(text.find("Foreign.Namespace.Value") != std::string::npos);
    QVERIFY(text.find("Strip.Curve.0.FutureField") != std::string::npos);
    auto roundTripped = striptool::makeDefaultModel();
    std::istringstream input(text);
    QVERIFY(striptool::readConfiguration(input, roundTripped).success);
    QCOMPARE(QString::fromStdString(roundTripped.curves[0].name),
             QStringLiteral("test:known:curve"));
    QCOMPARE(roundTripped.unknownFields.size(), std::size_t{4});
  }
  void configurationRejectsControlCharactersInNames() {
    for (char invalid : {'\0', '\x01', '\x7f'}) {
      const auto name = std::string("test") + invalid + "pv";
      auto model = striptool::makeDefaultModel();
      model.title = "unchanged";
      for (const char* header : {"StripConfig 1.2\nStrip.Curve.0.Name ", "CHANNEL "}) {
        std::istringstream input(header + name + "\n");
        QVERIFY(!striptool::readConfiguration(input, model).success);
        QVERIFY(!model.curves[0].nameSet);
        QCOMPARE(model.title, std::string("unchanged"));
      }
      model.curves[0].name = name;
      model.curves[0].nameSet = true;
      std::ostringstream output;
      QVERIFY(!striptool::writeConfiguration(output, model));
      QVERIFY(output.str().empty());
    }
  }
  void rejectsMalformedInputTransactionally() {
    auto model = striptool::makeDefaultModel();
    model.timing.timespanSeconds = 42;
    std::istringstream bad("StripConfig 1.2\nStrip.Time.Timespan nope\n");
    const auto result = striptool::readConfiguration(bad, model);
    QVERIFY(!result.success);
    QCOMPARE(result.diagnostics[0].line, std::size_t{2});
    QCOMPARE(model.timing.timespanSeconds, 42U);

    std::istringstream badIndex("StripConfig 1.2\nStrip.Curve.10.Name overflow\n");
    QVERIFY(!striptool::readConfiguration(badIndex, model).success);
    std::istringstream badPrecision("StripConfig 1.2\nStrip.Curve.0.Precision -1\n");
    QVERIFY(!striptool::readConfiguration(badPrecision, model).success);
  }
  void rejectsOversizedConfigurationsTransactionally() {
    auto model = striptool::makeDefaultModel();
    model.title = "original";
    const auto rejected = [&](const std::string& content) {
      std::istringstream input(content);
      const auto result = striptool::readConfiguration(input, model);
      return !result.success && model.title == "original" &&
             !result.diagnostics.empty();
    };
    QVERIFY(rejected("StripConfig 1.2\nStrip.Title changed\n" +
                     std::string(64 * 1024 + 1, 'x')));
    std::string tooManyLines = "StripConfig 1.2\nStrip.Title changed\n";
    tooManyLines.append(10000, '\n');
    QVERIFY(rejected(tooManyLines));
    std::string tooManyBytes = "StripConfig 1.2\nStrip.Title changed\n";
    for (int i = 0; i < 1025; ++i) {
      tooManyBytes.append(4095, 'x');
      tooManyBytes += '\n';
    }
    QVERIFY(rejected(tooManyBytes));
  }
  void writerRejectsConfigurationsBeyondReadLimits() {
    auto model = striptool::makeDefaultModel();
    std::istringstream longTitle(
        "StripConfig 1.2\nStrip.Title " + std::string(65520, 'A') + "\n");
    QVERIFY(striptool::readConfiguration(longTitle, model).success);
    std::ostringstream output;
    output << "untouched";
    std::string error;
    QVERIFY(!striptool::writeConfiguration(output, model, &error));
    QCOMPARE(error, std::string("configuration line exceeds the 64 KiB limit"));
    QCOMPARE(output.str(), std::string("untouched"));

    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const auto path = std::filesystem::u8path(
        (directory.path() + QStringLiteral("/config.stp")).toStdString());
    {
      std::ofstream original(path);
      original << "original";
    }
    QVERIFY(!striptool::FileWorkflow::save(path, model, &error));
    std::ifstream preserved(path);
    std::string saved;
    preserved >> saved;
    QCOMPARE(saved, std::string("original"));

    model = striptool::makeDefaultModel();
    std::string nearLimit = "StripConfig 1.2\n";
    for (int i = 0; i < 5000; ++i)
      nearLimit += "X " + std::string(809, 'a') + "\n";
    std::istringstream largeInput(nearLimit);
    QVERIFY(striptool::readConfiguration(largeInput, model).success);
    std::ostringstream largeOutput;
    error.clear();
    QVERIFY(!striptool::writeConfiguration(largeOutput, model, &error));
    QCOMPARE(error, std::string("configuration exceeds the 4 MiB size limit"));
    QVERIFY(largeOutput.str().empty());

    model = striptool::makeDefaultModel();
    std::string nearLineLimit = "StripConfig 1.2\n";
    for (int i = 0; i < 9998; ++i) nearLineLimit += "X 1\n";
    std::istringstream manyLines(nearLineLimit);
    QVERIFY(striptool::readConfiguration(manyLines, model).success);
    std::ostringstream lineOutput;
    error.clear();
    QVERIFY(!striptool::writeConfiguration(lineOutput, model, &error));
    QCOMPARE(error, std::string("configuration exceeds the line count limit"));
    QVERIFY(lineOutput.str().empty());

    model = striptool::makeDefaultModel();
    std::istringstream boundaryTitle(
        "StripConfig 1.2\nStrip.Title " + std::string(65506, 'B') + "\n");
    QVERIFY(striptool::readConfiguration(boundaryTitle, model).success);
    std::ostringstream boundaryOutput;
    QVERIFY(striptool::writeConfiguration(boundaryOutput, model));
    auto reopened = striptool::makeDefaultModel();
    std::istringstream boundaryRead(boundaryOutput.str());
    QVERIFY(striptool::readConfiguration(boundaryRead, reopened).success);
  }
  void clampsLegacyNumericRanges() {
    auto model = striptool::makeDefaultModel();
    std::istringstream input(
        "StripConfig 1.2\n"
        "Strip.Time.Timespan 0\n"
        "Strip.Time.NumSamples 2\n"
        "Strip.Time.SampleInterval 0\n"
        "Strip.Time.RefreshInterval 0\n"
        "Strip.Option.GridXon 99\n"
        "Strip.Option.GraphLineWidth 99\n");
    QVERIFY(striptool::readConfiguration(input, model).success);
    QCOMPARE(model.timing.timespanSeconds, 1U);
    QCOMPARE(model.timing.numberOfSamples, 2);
    QCOMPARE(model.timing.sampleIntervalSeconds, 0.01);
    QCOMPARE(model.timing.refreshIntervalSeconds, 0.1);
    QCOMPARE(model.graph.xGrid, striptool::GridMode::Some);
    QCOMPARE(model.graph.lineWidth, 10);
  }
  void clampsTimespanToControlsRange() {
    // Motif reads Timespan as unsigned, but the Timing tab and -history stop
    // at INT_MAX. A larger file value must not reach the spin box, which
    // would show 1 and write 1 s back on the next timing edit.
    constexpr unsigned maximum = std::numeric_limits<int>::max();
    for (const char* text : {"StripConfig 1.2\nStrip.Time.Timespan 2147483647\n",
                             "StripConfig 1.2\nStrip.Time.Timespan 2147483648\n",
                             "StripConfig 1.2\nStrip.Time.Timespan 3000000000\n",
                             "StripConfig 1.2\nStrip.Time.Timespan 4294967295\n",
                             "TIMESPAN 3000000000\n"}) {
      auto model = striptool::makeDefaultModel();
      std::istringstream input(text);
      QVERIFY2(striptool::readConfiguration(input, model).success, text);
      QCOMPARE(model.timing.timespanSeconds, maximum);
      striptool::ControlsWindow controls(&model);
      auto* timespan = controls.findChild<QSpinBox*>(QStringLiteral("timespanSeconds"));
      QVERIFY(timespan);
      QCOMPARE(timespan->value(), std::numeric_limits<int>::max());
      controls.findChild<QSpinBox*>(QStringLiteral("sampleCount"))->setValue(4096);
      QCOMPARE(model.timing.numberOfSamples, 4096);
      QCOMPARE(model.timing.timespanSeconds, maximum);
    }
  }
  void readsConfigurationWithUtf8Bom() {
    // Some Windows editors and PowerShell save UTF-8 with a byte order mark.
    // It must not hide the StripConfig header or the first legacy record.
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    for (const char* name : {"canonical-1.2.stp", "legacy-format.stp"}) {
      auto expected = striptool::makeDefaultModel();
      const auto plain = striptool::readConfigurationFile(fixture(name), expected);
      QVERIFY2(plain.success, name);
      std::ostringstream expectedText;
      QVERIFY(striptool::writeConfiguration(expectedText, expected));

      std::ifstream source(fixture(name), std::ios::binary);
      std::ostringstream contents;
      contents << source.rdbuf();
      std::string crlf;
      for (char character : contents.str()) {
        if (character == '\n') crlf += '\r';
        crlf += character;
      }
      const auto path = std::filesystem::u8path(
          directory.filePath(QString::fromLatin1(name)).toStdString());
      for (const std::string& text : {contents.str(), crlf}) {
        { std::ofstream out(path, std::ios::binary); out << "\xEF\xBB\xBF" << text; }
        auto model = striptool::makeDefaultModel();
        const auto result = striptool::readConfigurationFile(path, model);
        QVERIFY2(result.success, result.diagnostics.empty() ? name
                                     : result.diagnostics.front().message.c_str());
        QCOMPARE(result.legacyFormat, plain.legacyFormat);
        std::ostringstream output;
        QVERIFY(striptool::writeConfiguration(output, model));
        QCOMPARE(QString::fromStdString(output.str()),
                 QString::fromStdString(expectedText.str()));
      }
    }
  }
  void appliesLayersInOrder() {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const auto temporary = std::filesystem::u8path(directory.path().toStdString());
    const auto site = temporary / "site.stp";
    const auto user = temporary / "user.stp";
    const auto explicitFile = temporary / "explicit.stp";
    { std::ofstream out(site); out << "StripConfig 1.2\nStrip.Time.Timespan 100\nStrip.Option.GraphLineWidth 1\n"; }
    { std::ofstream out(user); out << "StripConfig 1.2\nStrip.Time.Timespan 200\n"; }
    { std::ofstream out(explicitFile); out << "StripConfig 1.2\nStrip.Time.Timespan 300\n"; }
    auto model = striptool::makeDefaultModel();
    QVERIFY(striptool::loadConfigurationLayers({site, user, explicitFile}, model).success);
    QCOMPARE(model.timing.timespanSeconds, 300U);
    QCOMPARE(model.graph.lineWidth, 1);
  }
  void writerRejectsInvalidModels() {
    auto model = striptool::makeDefaultModel();
    model.curves[0].nameSet = true;
    model.curves[0].name.assign(striptool::kMaximumCurveNameLength + 1, 'x');
    std::ostringstream output;
    std::string error;
    QVERIFY(!striptool::writeConfiguration(output, model, &error));
    QVERIFY(!error.empty());
    QVERIFY(output.str().empty());
  }
  void configurationRoundTripsFullDoublePrecision() {
    auto model = striptool::makeDefaultModel();
    model.curves[0].name = "precision:pv";
    model.curves[0].nameSet = true;
    model.curves[0].minimum = std::nextafter(1.0, 2.0);
    model.curves[0].minimumSet = true;
    model.curves[0].maximum = std::nextafter(2.0, 3.0);
    model.curves[0].maximumSet = true;
    std::ostringstream output;
    QVERIFY(striptool::writeConfiguration(output, model));
    std::istringstream input(output.str());
    auto loaded = striptool::makeDefaultModel();
    QVERIFY(striptool::readConfiguration(input, loaded).success);
    QCOMPARE(loaded.curves[0].minimum, model.curves[0].minimum);
    QCOMPARE(loaded.curves[0].maximum, model.curves[0].maximum);
  }
  void configurationWritesDiscoveredChannelMetadata() {
    auto model = striptool::makeDefaultModel();
    auto& curve = model.curves[0];
    curve.name = "metadata:pv";
    curve.nameSet = true;
    curve.units = "mA";
    curve.comment = "Discovered channel description";
    curve.precision = 7;
    curve.minimum = -123.456789012345;
    curve.maximum = 987.654321098765;
    curve.unitsDiscovered = true;
    curve.commentDiscovered = true;
    curve.precisionDiscovered = true;
    curve.minimumDiscovered = true;
    curve.maximumDiscovered = true;
    QVERIFY(!curve.unitsSet);
    QVERIFY(!curve.commentSet);
    QVERIFY(!curve.precisionSet);
    QVERIFY(!curve.minimumSet);
    QVERIFY(!curve.maximumSet);

    std::ostringstream output;
    QVERIFY(striptool::writeConfiguration(output, model));
    const auto text = output.str();
    QVERIFY(text.find("Strip.Curve.0.Units") != std::string::npos);
    QVERIFY(text.find("Strip.Curve.0.Comment") != std::string::npos);
    QVERIFY(text.find("Strip.Curve.0.Precision") != std::string::npos);
    QVERIFY(text.find("Strip.Curve.0.Min") != std::string::npos);
    QVERIFY(text.find("Strip.Curve.0.Max") != std::string::npos);

    auto loaded = striptool::makeDefaultModel();
    std::istringstream input(text);
    QVERIFY(striptool::readConfiguration(input, loaded).success);
    QCOMPARE(QString::fromStdString(loaded.curves[0].units), QStringLiteral("mA"));
    QCOMPARE(QString::fromStdString(loaded.curves[0].comment),
             QStringLiteral("Discovered channel description"));
    QCOMPARE(loaded.curves[0].precision, 7);
    QCOMPARE(loaded.curves[0].minimum, curve.minimum);
    QCOMPARE(loaded.curves[0].maximum, curve.maximum);
  }
  void configurationOmitsDiscoveredUnitsThatAreNotOneWord() {
    // An IOC EGU such as "deg C" must not make the saved file unreadable.
    auto model = striptool::makeDefaultModel();
    model.curves[0].name = "metadata:temperature";
    model.curves[0].nameSet = true;
    model.curves[0].units = "deg C";
    model.curves[0].unitsDiscovered = true;
    model.curves[1].name = "metadata:current";
    model.curves[1].nameSet = true;
    model.curves[1].units = "mA";
    model.curves[1].unitsDiscovered = true;

    std::ostringstream output;
    QVERIFY(striptool::writeConfiguration(output, model));
    const auto text = output.str();
    QVERIFY(text.find("Strip.Curve.0.Units") == std::string::npos);
    QVERIFY(text.find("Strip.Curve.1.Units") != std::string::npos);

    auto loaded = striptool::makeDefaultModel();
    std::istringstream input(text);
    const auto result = striptool::readConfiguration(input, loaded);
    QVERIFY2(result.success, result.diagnostics.empty() ? ""
                                 : result.diagnostics.front().message.c_str());
    QCOMPARE(QString::fromStdString(loaded.curves[0].name),
             QStringLiteral("metadata:temperature"));
    QVERIFY(!loaded.curves[0].unitsSet);
    QCOMPARE(QString::fromStdString(loaded.curves[1].units), QStringLiteral("mA"));
  }
  void readsLegacyWrittenUnitsFixture() {
    // Motif StripTool saves whatever EGU each channel reported on connect,
    // including an empty value and units such as "deg C".
    auto model = striptool::makeDefaultModel();
    const auto result = striptool::readConfigurationFile(
        fixture("legacy-written-units-1.2.stp"), model);
    QVERIFY2(result.success, result.diagnostics.empty() ? "parse failed"
                                 : result.diagnostics.front().message.c_str());
    QVERIFY(!result.legacyFormat);
    QCOMPARE(QString::fromStdString(model.curves[0].name), QStringLiteral("test:units:none"));
    QCOMPARE(QString::fromStdString(model.curves[2].name), QStringLiteral("test:units:degc"));
    QVERIFY(!model.curves[0].unitsSet);
    QVERIFY(!model.curves[1].unitsSet);
    QVERIFY(!model.curves[2].unitsSet);
    QVERIFY(model.curves[3].unitsSet);
    QCOMPARE(QString::fromStdString(model.curves[3].units), QStringLiteral("mm"));
    QCOMPARE(model.curves[2].maximum, 23.0);

    std::ostringstream output;
    QVERIFY(striptool::writeConfiguration(output, model));
    const auto text = output.str();
    std::istringstream lines(text);
    std::string line;
    int unitsLines = 0;
    while (std::getline(lines, line)) {
      const auto separator = line.find_first_of(" \t");
      const std::string key = line.substr(0, separator);
      if (key.size() < 6 || key.compare(key.size() - 6, 6, ".Units") != 0) continue;
      ++unitsLines;
      const auto first = line.find_first_not_of(" \t", separator);
      QVERIFY2(first != std::string::npos, line.c_str());
      QVERIFY2(line.find_first_of(" \t", first) == std::string::npos, line.c_str());
    }
    QCOMPARE(unitsLines, 1);
    QVERIFY(text.find("Strip.Curve.3.Units           mm\n") != std::string::npos);

    auto reloaded = striptool::makeDefaultModel();
    std::istringstream input(text);
    const auto reloadResult = striptool::readConfiguration(input, reloaded);
    QVERIFY2(reloadResult.success, reloadResult.diagnostics.empty() ? "parse failed"
                                       : reloadResult.diagnostics.front().message.c_str());
    QVERIFY(!reloaded.curves[0].unitsSet);
    QVERIFY(!reloaded.curves[2].unitsSet);
    QCOMPARE(QString::fromStdString(reloaded.curves[3].units), QStringLiteral("mm"));

    // Name stays strict: legacy never writes an empty or multi-word name.
    std::istringstream emptyName("StripConfig 1.2\nStrip.Curve.0.Name            \n");
    QVERIFY(!striptool::readConfiguration(emptyName, reloaded).success);
    std::istringstream spacedName("StripConfig 1.2\nStrip.Curve.0.Name            a b\n");
    QVERIFY(!striptool::readConfiguration(spacedName, reloaded).success);
    std::istringstream longUnits("StripConfig 1.2\nStrip.Curve.0.Units " +
                                 std::string(striptool::kMaximumUnitsLength + 1, 'u') + "\n");
    QVERIFY(!striptool::readConfiguration(longUnits, reloaded).success);
  }
  void configurationNumbersIgnoreCommaLocale() {
    const auto restoreLocale = qScopeGuard([] { std::setlocale(LC_NUMERIC, "C"); });
    if (!useCommaNumericLocale()) QSKIP("no comma-decimal locale is installed");
    auto model = striptool::makeDefaultModel();
    auto result = striptool::readConfigurationFile(fixture("canonical-1.2.stp"), model);
    QVERIFY2(result.success, result.diagnostics.empty() ? "parse failed"
                                 : result.diagnostics.front().message.c_str());
    QCOMPARE(model.timing.sampleIntervalSeconds, 0.1);
    QCOMPARE(model.timing.refreshIntervalSeconds, 0.5);
    auto legacy = striptool::makeDefaultModel();
    QVERIFY(striptool::readConfigurationFile(fixture("legacy-format.stp"), legacy).success);
    QCOMPARE(legacy.timing.sampleIntervalSeconds, 0.5);
    QCOMPARE(legacy.curves[1].minimum, 0.01);

    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const auto path = std::filesystem::u8path(
        directory.filePath(QStringLiteral("comma-locale.stp")).toStdString());
    model.timing.sampleIntervalSeconds = 0.25;
    model.timing.refreshIntervalSeconds = 0.75;
    model.curves[0].minimum = -2.5;
    model.curves[0].minimumSet = true;
    model.curves[0].maximum = 1.5;
    model.curves[0].maximumSet = true;
    std::string error;
    QVERIFY2(striptool::FileWorkflow::save(path, model, &error), error.c_str());
    auto reopened = striptool::makeDefaultModel();
    result = striptool::FileWorkflow::open(path, reopened);
    QVERIFY2(result.success, result.diagnostics.empty() ? "parse failed"
                                 : result.diagnostics.front().message.c_str());
    QCOMPARE(reopened.timing.sampleIntervalSeconds, 0.25);
    QCOMPARE(reopened.timing.refreshIntervalSeconds, 0.75);
    QCOMPARE(reopened.curves[0].minimum, -2.5);
    QCOMPARE(reopened.curves[0].maximum, 1.5);
  }
  void configurationAcceptsLegacyCommaDecimals() {
    // Motif StripTool writes numbers with printf in the user's locale.
    auto model = striptool::makeDefaultModel();
    std::istringstream input(
        "StripConfig                   1.2\n"
        "Strip.Time.SampleInterval     1,000000\n"
        "Strip.Time.RefreshInterval    2,500000\n"
        "Strip.Curve.0.Name            comma:pv\n"
        "Strip.Curve.0.Min             -1,5e-03\n");
    auto result = striptool::readConfiguration(input, model);
    QVERIFY2(result.success, result.diagnostics.empty() ? "parse failed"
                                 : result.diagnostics.front().message.c_str());
    QCOMPARE(model.timing.sampleIntervalSeconds, 1.0);
    QCOMPARE(model.timing.refreshIntervalSeconds, 2.5);
    QCOMPARE(model.curves[0].minimum, -1.5e-3);

    auto legacy = striptool::makeDefaultModel();
    std::istringstream legacyInput(
        "SAMPLEFREQUENCY 0,5\nTIMESPAN 600\nCHANNEL comma:legacy\nMINIMUM -0,25\n");
    result = striptool::readConfiguration(legacyInput, legacy);
    QVERIFY(result.success);
    QCOMPARE(legacy.timing.sampleIntervalSeconds, 0.5);
    QCOMPARE(legacy.curves[0].minimum, -0.25);

    for (const char* text : {"1,000.5", "1.000,5", "1,000,5"}) {
      std::istringstream bad(std::string("StripConfig 1.2\nStrip.Time.SampleInterval ") +
                             text + "\n");
      QVERIFY2(!striptool::readConfiguration(bad, model).success, text);
    }
  }
  void configurationRoundTripsSubnormalLimits() {
    auto model = striptool::makeDefaultModel();
    model.curves[0].name = "subnormal:pv";
    model.curves[0].nameSet = true;
    model.curves[0].minimum = std::numeric_limits<double>::denorm_min() * 1000;
    model.curves[0].minimumSet = true;
    model.curves[0].maximum = 1.0;
    model.curves[0].maximumSet = true;
    QCOMPARE(std::fpclassify(model.curves[0].minimum), FP_SUBNORMAL);
    std::ostringstream output;
    QVERIFY(striptool::writeConfiguration(output, model));
    std::istringstream input(output.str());
    auto loaded = striptool::makeDefaultModel();
    const auto result = striptool::readConfiguration(input, loaded);
    QVERIFY2(result.success, result.diagnostics.empty() ? "parse failed"
                                 : result.diagnostics.front().message.c_str());
    QCOMPARE(loaded.curves[0].minimum, model.curves[0].minimum);

    std::istringstream overflow("StripConfig 1.2\nStrip.Curve.0.Max 1e400\n");
    QVERIFY(!striptool::readConfiguration(overflow, loaded).success);
  }
  void configurationSavesLineBreaksAsSpaces() {
    // A multi-line title paste or a channel .DESC holding a newline must not
    // start a new line that adds or replaces fields when the file is reopened.
    auto model = striptool::makeDefaultModel();
    model.title = "Linac\nStrip.Curve.3.Name INJECTED:PV";
    model.curves[0].name = "real:pv";
    model.curves[0].nameSet = true;
    model.curves[0].comment = "x\nStrip.Curve.0.Name OTHER:PV";
    model.curves[0].commentDiscovered = true;
    model.curves[1].name = "second:pv";
    model.curves[1].nameSet = true;
    model.curves[1].comment = std::string("Line one\r\nLine\ttwo\0end", 22);
    model.curves[1].commentSet = true;

    std::ostringstream output;
    QVERIFY(striptool::writeConfiguration(output, model));
    const auto text = output.str();

    auto loaded = striptool::makeDefaultModel();
    std::istringstream input(text);
    const auto result = striptool::readConfiguration(input, loaded);
    QVERIFY2(result.success, result.diagnostics.empty() ? "parse failed"
                                 : result.diagnostics.front().message.c_str());
    QCOMPARE(QString::fromStdString(loaded.title),
             QStringLiteral("Linac Strip.Curve.3.Name INJECTED:PV"));
    QCOMPARE(QString::fromStdString(loaded.curves[0].name), QStringLiteral("real:pv"));
    QCOMPARE(QString::fromStdString(loaded.curves[0].comment),
             QStringLiteral("x Strip.Curve.0.Name OTHER:PV"));
    QCOMPARE(QString::fromStdString(loaded.curves[1].name), QStringLiteral("second:pv"));
    QCOMPARE(QString::fromStdString(loaded.curves[1].comment),
             QStringLiteral("Line one  Line two end"));
    int named = 0;
    for (const auto& curve : loaded.curves) named += curve.nameSet ? 1 : 0;
    QCOMPARE(named, 2);
    QVERIFY(loaded.unknownFields.empty());
    for (const char c : text)
      QVERIFY2(c == '\n' || static_cast<unsigned char>(c) >= 0x20, text.c_str());
    std::ostringstream resaved;
    QVERIFY(striptool::writeConfiguration(resaved, loaded));
    QCOMPARE(QString::fromStdString(resaved.str()), QString::fromStdString(text));

    // The reader splits words on the writer's separators, so a name with an
    // interior carriage return fails at its line instead of failing each save.
    std::istringstream crName(
        "StripConfig 1.2\nStrip.Title t\nStrip.Curve.0.Name            a\rb\r\n");
    auto unchanged = loaded;
    const auto crResult = striptool::readConfiguration(crName, unchanged);
    QVERIFY(!crResult.success);
    QCOMPARE(crResult.diagnostics.size(), std::size_t{1});
    QCOMPARE(crResult.diagnostics[0].line, std::size_t{3});
    QCOMPARE(QString::fromStdString(unchanged.curves[0].name), QStringLiteral("real:pv"));
    std::istringstream crChannel("SAMPLEFREQUENCY 1\nCHANNEL a\rb\n");
    const auto crLegacy = striptool::readConfiguration(crChannel, unchanged);
    QVERIFY(!crLegacy.success);
    QCOMPARE(crLegacy.diagnostics[0].line, std::size_t{2});
    // Such units are ignored like other multi-word units, so Save still works.
    std::istringstream crUnits(
        "StripConfig 1.2\r\nStrip.Curve.0.Name a:b\r\nStrip.Curve.0.Units de\rgC\r\n");
    auto crUnitsModel = striptool::makeDefaultModel();
    QVERIFY(striptool::readConfiguration(crUnits, crUnitsModel).success);
    QCOMPARE(QString::fromStdString(crUnitsModel.curves[0].name), QStringLiteral("a:b"));
    QVERIFY(!crUnitsModel.curves[0].unitsSet);
    std::ostringstream crUnitsOutput;
    QVERIFY(striptool::writeConfiguration(crUnitsOutput, crUnitsModel));
  }
  void configurationPreservesLongUnknownKeys() {
    // Preserved unknown keys have no length limit. One of 30 or more
    // characters still needs a space before its value, or each save merges
    // the next word into the key (and a Strip.Curve key gains a fourth part).
    const std::vector<std::pair<std::string, std::string>> expected = {
        {"Foreign.Namespace.AVeryLongKey", "alpha beta gamma"},
        {"Foreign.Namespace.AVeryLongKeyName", "alpha beta"},
        {"Strip.Curve.FutureLongAttribute", "1.5"}};
    QCOMPARE(expected[1].first.size(), std::size_t{34});
    std::string text = "StripConfig 1.2\nStrip.Curve.0.Name long:key:pv\n";
    for (const auto& [key, value] : expected) text += key + " " + value + "\n";
    auto model = striptool::makeDefaultModel();
    std::istringstream input(text);
    QVERIFY(striptool::readConfiguration(input, model).success);
    std::string firstSave;
    for (int pass = 0;; ++pass) {
      QCOMPARE(QString::fromStdString(model.curves[0].name), QStringLiteral("long:key:pv"));
      QCOMPARE(model.unknownFields.size(), expected.size());
      for (std::size_t i = 0; i < expected.size(); ++i) {
        QCOMPARE(QString::fromStdString(model.unknownFields[i].key),
                 QString::fromStdString(expected[i].first));
        QCOMPARE(QString::fromStdString(model.unknownFields[i].value),
                 QString::fromStdString(expected[i].second));
      }
      if (pass == 2) break;
      std::ostringstream output;
      QVERIFY(striptool::writeConfiguration(output, model));
      const auto written = output.str();
      for (const auto& [key, value] : expected)
        QVERIFY2(written.find('\n' + key + ' ' + value + '\n') != std::string::npos,
                 written.c_str());
      if (pass == 0) firstSave = written;
      QCOMPARE(QString::fromStdString(written), QString::fromStdString(firstSave));
      model = striptool::makeDefaultModel();
      std::istringstream reread(written);
      const auto result = striptool::readConfiguration(reread, model);
      QVERIFY2(result.success, result.diagnostics.empty() ? "parse failed"
                                   : result.diagnostics.front().message.c_str());
    }

    // Shorter keys keep the legacy layout: padded so the value starts in
    // column 31, exactly as Motif StripTool writes them.
    for (const char* name : {"canonical-1.2.stp", "derived-samples-1.2.stp",
                             "legacy-format.stp", "legacy-written-units-1.2.stp",
                             "unknown-fields-1.2.stp", "visual-baseline-1.2.stp"}) {
      auto fixtureModel = striptool::makeDefaultModel();
      QVERIFY2(striptool::readConfigurationFile(fixture(name), fixtureModel).success, name);
      std::ostringstream output;
      QVERIFY(striptool::writeConfiguration(output, fixtureModel));
      std::istringstream lines(output.str());
      std::string line;
      while (std::getline(lines, line)) {
        const auto key = line.substr(0, line.find(' '));
        QVERIFY2(key.size() < 30 && line.size() >= 30 &&
                     line.find_first_not_of(' ', key.size()) ==
                         (line.size() == 30 ? std::string::npos : 30),
                 (std::string(name) + ": " + line).c_str());
      }
    }
  }
  void followsLegacySearchOrder() {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const auto root = std::filesystem::u8path(directory.path().toStdString());
    const auto current = root / "current";
    const auto search = root / "search";
    std::error_code error;
    QVERIFY(std::filesystem::create_directories(current, error));
    QVERIFY(std::filesystem::create_directories(search, error));
    { std::ofstream out(search / "example.stp"); out << "StripConfig 1.2\n"; }
    QCOMPARE(striptool::findConfigurationFile("example.stp", current, search.string()),
             search / "example.stp");
    { std::ofstream out(current / "example.stp"); out << "StripConfig 1.2\n"; }
    QCOMPARE(striptool::findConfigurationFile("example.stp", current, search.string()),
             current / "example.stp");
    QCOMPARE(striptool::findStartupConfiguration("example.stp", current, search.string()),
             current / "example.stp");
    { std::ofstream out(current / "StripTool.stp"); out << "StripConfig 1.2\n"; }
    QCOMPARE(striptool::findStartupConfiguration("", current, search.string()),
             current / "StripTool.stp");
    QCOMPARE(striptool::findStartupConfiguration("missing.stp", current, search.string()),
             current / "StripTool.stp");
  }
  void sampleBufferWrapsAndHonorsMemoryLimit() {
    striptool::SampleBuffer buffer(3);
    const auto base = std::chrono::system_clock::time_point{};
    for (int i = 0; i < 5; ++i)
      buffer.append({base + std::chrono::seconds(i), static_cast<double>(i),
                     static_cast<std::uint16_t>(i), 0});
    QCOMPARE(buffer.size(), std::size_t{3});
    const auto samples = buffer.samples();
    QCOMPARE(samples[0].value, 2.0);
    QCOMPARE(samples[2].timestamp, base + std::chrono::seconds(4));
    striptool::SampleBuffer limited(1000, sizeof(striptool::Sample) * 2);
    QCOMPARE(limited.capacity(), std::size_t{2});
  }
  void sampleBufferRecordsFirstEvictedTimestamp() {
    const auto base = std::chrono::system_clock::from_time_t(1000);
    const auto at = [base](int i) { return base + std::chrono::seconds(i); };
    striptool::SampleBuffer buffer(3);
    for (int i = 0; i < 3; ++i) buffer.append({at(i), double(i), 0, 0});
    QVERIFY(!buffer.firstEvicted());  // full, but nothing discarded yet
    buffer.append({at(3), 3.0, 0, 0});
    QVERIFY(buffer.firstEvicted());
    QCOMPARE(*buffer.firstEvicted(), at(0));
    buffer.append({at(4), 4.0, 0, 0});
    QCOMPARE(*buffer.firstEvicted(), at(0));  // the first, not the newest
    buffer.clear();
    QVERIFY(!buffer.firstEvicted());

    // Shrinking the capacity discards the oldest samples too.
    for (int i = 10; i < 13; ++i) buffer.append({at(i), double(i), 0, 0});
    buffer.setCapacity(5);
    QVERIFY(!buffer.firstEvicted());
    buffer.setCapacity(2);
    QVERIFY(buffer.firstEvicted());
    QCOMPARE(*buffer.firstEvicted(), at(10));
    QCOMPARE(buffer.samples().front().timestamp, at(11));
    buffer.append({at(13), 13.0, 0, 0});
    QCOMPARE(*buffer.firstEvicted(), at(10));
    buffer.clear();
    buffer.append({at(20), 20.0, 0, 0});
    buffer.setCapacity(1);
    QVERIFY(!buffer.firstEvicted());
    buffer.append({at(21), 21.0, 0, 0});
    QCOMPARE(*buffer.firstEvicted(), at(20));
  }
  void decimationPreservesChronologyAndExtrema() {
    std::vector<striptool::Sample> samples;
    const auto base = std::chrono::system_clock::time_point{};
    for (int i = 0; i < 20; ++i)
      samples.push_back({base + std::chrono::seconds(i), i == 7 ? 100.0 : double(i), 0, 0});
    const auto reduced = striptool::decimateSamples(samples, 8);
    QVERIFY(reduced.size() <= std::size_t{8});
    QCOMPARE(reduced.front().timestamp, samples.front().timestamp);
    QCOMPARE(reduced.back().timestamp, samples.back().timestamp);
    QVERIFY(std::any_of(reduced.begin(), reduced.end(),
                        [](const auto& sample) { return sample.value == 100.0; }));
    QVERIFY(std::is_sorted(reduced.begin(), reduced.end(), [](const auto& a, const auto& b) {
      return a.timestamp < b.timestamp;
    }));
    for (std::size_t budget = 1; budget <= 24; ++budget)
      QVERIFY(striptool::decimateSamples(samples, budget).size() <= budget);
  }
  void disconnectedIntervalsSurviveDecimation() {
    const auto base = std::chrono::system_clock::time_point{};
    std::vector<striptool::Sample> samples;
    for (int i = 0; i < 100; ++i)
      samples.push_back({base + std::chrono::seconds(i), double(i), 0, 0});
    samples[50].plotable = false;
    samples[50].value = 1e9;
    const auto reduced = striptool::decimateSamples(samples, 12);
    QVERIFY(reduced.size() <= std::size_t{12});
    QVERIFY(std::any_of(reduced.begin(), reduced.end(), [](const auto& sample) {
      return !sample.plotable;
    }));
    const auto range = striptool::sampleValueRange(samples, striptool::ScaleMode::Linear);
    QVERIFY(range.has_value());
    QVERIFY(range->maximum < 1e9);
  }
  void denseDecimationRetainsStepTransitionsAndSpikes() {
    const auto base = std::chrono::system_clock::time_point{};
    std::vector<striptool::Sample> samples;
    for (int i = 0; i < 1000; ++i) {
      double value = 10.0;
      if (i == 401) value = 250.0;
      if (i >= 650) value = 40.0;
      samples.push_back({base + std::chrono::milliseconds(i), value, 0, 0});
    }
    const auto reduced = striptool::decimateSamples(samples, 24);
    QVERIFY(reduced.size() <= std::size_t{24});
    QVERIFY(std::any_of(reduced.begin(), reduced.end(), [](const auto& sample) {
      return sample.value == 250.0;
    }));
    const auto spike = std::find_if(reduced.begin(), reduced.end(), [](const auto& sample) {
      return sample.value == 250.0;
    });
    QVERIFY(spike != reduced.end());
    QVERIFY(std::next(spike) != reduced.end());
    QCOMPARE(std::next(spike)->timestamp, base + std::chrono::milliseconds(402));
    QCOMPARE(std::next(spike)->value, 10.0);
    QVERIFY(std::any_of(reduced.begin(), reduced.end(), [](const auto& sample) {
      return sample.value == 40.0;
    }));
    QVERIFY(std::is_sorted(reduced.begin(), reduced.end(), [](const auto& a, const auto& b) {
      return a.timestamp < b.timestamp;
    }));
  }
  void denseGapsRetainDataWithoutJoiningDisconnectedSegments() {
    const auto base = std::chrono::system_clock::time_point{};
    std::vector<striptool::Sample> samples;
    for (int i = 0; i < 100; ++i)
      samples.push_back({base + std::chrono::seconds(i), double(i), 0, 0,
                         i % 2 == 0});
    const auto reduced = striptool::decimateSamples(samples, 8);
    QVERIFY(reduced.size() <= std::size_t{8});
    QVERIFY(std::any_of(reduced.begin(), reduced.end(),
                        [](const auto& sample) { return sample.plotable; }));
    QVERIFY(std::any_of(reduced.begin(), reduced.end(),
                        [](const auto& sample) { return !sample.plotable; }));
    for (std::size_t i = 1; i < reduced.size(); ++i)
      QVERIFY(!reduced[i - 1].plotable || !reduced[i].plotable);
    QVERIFY(striptool::sampleValueRange(reduced, striptool::ScaleMode::Linear));
    for (int gapPeriod = 2; gapPeriod <= 5; ++gapPeriod) {
      for (auto& sample : samples) {
        const auto offset = std::chrono::duration_cast<std::chrono::seconds>(
            sample.timestamp - base).count();
        sample.plotable = offset % gapPeriod != 1;
      }
      for (std::size_t budget = 3; budget <= 12; ++budget) {
        const auto points = striptool::decimateSamples(samples, budget);
        QVERIFY(points.size() <= budget);
        QVERIFY(std::is_sorted(points.begin(), points.end(),
                               [](const auto& a, const auto& b) {
                                 return a.timestamp < b.timestamp;
                               }));
        for (std::size_t i = 1; i < points.size(); ++i) {
          if (!points[i - 1].plotable || !points[i].plotable) continue;
          const auto first = std::chrono::duration_cast<std::chrono::seconds>(
              points[i - 1].timestamp - base).count();
          const auto last = std::chrono::duration_cast<std::chrono::seconds>(
              points[i].timestamp - base).count();
          for (auto original = first + 1; original < last; ++original)
            QVERIFY(samples[static_cast<std::size_t>(original)].plotable);
        }
      }
    }
  }
  void logDecimationKeepsNonPositiveGap() {
    const auto base = std::chrono::system_clock::time_point{};
    std::vector<striptool::Sample> samples;
    for (int i = 0; i < 20; ++i)
      samples.push_back({base + std::chrono::seconds(i), i == 10 ? 0.0 : 2.0, 0, 0});
    const auto selected = striptool::selectSamples(
        samples, samples.front().timestamp, samples.back().timestamp, 5,
        striptool::ScaleMode::Log10);
    QVERIFY(std::any_of(selected.begin(), selected.end(), [](const auto& sample) {
      return !sample.plotable && sample.value == 0.0;
    }));
    QVERIFY(selected.size() <= std::size_t{5});
  }
  void traceKeepsSeparateGapsWithinOnePixel() {
    using namespace std::chrono;
    const auto base = system_clock::time_point{};
    const std::vector<striptool::Sample> samples{
        {base, 1}, {base + seconds(1), 0, 0, 0, false}, {base + seconds(2), 4},
        {base + seconds(3), 0, 0, 0, false}, {base + seconds(4), 2}};
    const auto trace = striptool::selectTraceSamples(
        samples, base, base + seconds(5), seconds(10));
    QCOMPARE(trace.size(), samples.size());
    QVERIFY(!trace[1].plotable && !trace[3].plotable);
  }
  void traceSelectionIsStableAsViewScrolls() {
    using std::chrono::hours;
    using std::chrono::seconds;
    // Ten hours of 1 Hz decay and top-up, drawn 800 pixels wide (45 s each).
    const auto base = std::chrono::system_clock::time_point{} + hours(1000);
    std::vector<striptool::Sample> samples;
    for (int i = 0; i < 36000; ++i)
      samples.push_back({base + seconds(i),
                         200.0 - (i % 120) * 0.01 + ((i * 7919) % 13) * 0.001, 0, 0});
    samples[20000].value = 250.0;
    samples[25000].plotable = false;
    const auto window = hours(10);
    const auto bucket = std::chrono::system_clock::duration(window) / 800;
    const auto between = [](const std::vector<striptool::Sample>& trace,
                            std::chrono::system_clock::time_point from,
                            std::chrono::system_clock::time_point to) {
      std::vector<std::tuple<std::int64_t, double, bool>> points;
      for (const auto& sample : trace)
        if (sample.timestamp >= from && sample.timestamp < to)
          points.emplace_back(sample.timestamp.time_since_epoch().count(),
                              sample.value, sample.plotable);
      return points;
    };
    const auto referenceEnd = base + seconds(35000);
    const auto reference = striptool::selectTraceSamples(
        samples, referenceEnd - window, referenceEnd, bucket);
    QVERIFY(reference.size() <= std::size_t{5 * 802});
    QVERIFY(reference.size() < samples.size() / 4);
    QVERIFY(std::is_sorted(reference.begin(), reference.end(), [](const auto& a, const auto& b) {
      return a.timestamp < b.timestamp;
    }));
    const auto spike = std::find_if(reference.begin(), reference.end(),
                                    [](const auto& sample) { return sample.value == 250.0; });
    QVERIFY(spike != reference.end() && std::next(spike) != reference.end());
    // A spike is held no longer than one pixel column.
    QVERIFY(std::next(spike)->timestamp - spike->timestamp < bucket);
    QVERIFY(std::any_of(reference.begin(), reference.end(),
                        [](const auto& sample) { return !sample.plotable; }));

    for (int shift = 1; shift <= 90; shift += 7) {
      const auto end = referenceEnd + seconds(shift);
      const auto trace = striptool::selectTraceSamples(samples, end - window, end, bucket);
      const auto from = end - window + 2 * bucket;
      const auto to = referenceEnd - 2 * bucket;
      QVERIFY2(between(trace, from, to) == between(reference, from, to),
               "Scrolling the view changed the trace away from its edges");
    }
  }
  void outageBeforeFirstReadingEndsArchivedHold() {
    using striptool::ConnectionState;
    FakeChannelProvider provider;
    striptool::AcquisitionManager acquisition(&provider);
    const auto id = acquisition.addChannel(QStringLiteral("test:early-outage"));
    provider.publishConnection(id, ConnectionState::Connecting);
    provider.publishConnection(id, ConnectionState::Connected);
    QVERIFY(acquisition.buffer(id)->empty());
    const auto archived = std::chrono::system_clock::now() - std::chrono::minutes(1);
    provider.publishConnection(id, ConnectionState::Error);
    provider.publishConnection(id, ConnectionState::Disconnected);
    const auto joined = striptool::joinHistoricalAndLive(
        {{archived, 12.0}}, acquisition.buffer(id)->samples());
    QCOMPARE(joined.size(), std::size_t{2});
    QVERIFY(!joined.back().plotable);
    QVERIFY(!acquisition.metadata(id).lastUpdate);
  }
  void lateMetadataDoesNotReconnectAnOfflineChannel() {
    using striptool::ConnectionState;
    FakeChannelProvider provider;
    striptool::AcquisitionManager acquisition(&provider);
    const auto id = acquisition.addChannel(QStringLiteral("test:late"));
    provider.publishConnection(id, ConnectionState::Connected);
    provider.publishConnection(id, ConnectionState::Disconnected);
    striptool::ChannelMetadata metadata;
    metadata.connection = ConnectionState::Connected;
    metadata.units = "A";
    provider.publishMetadata(id, metadata);
    QCOMPARE(acquisition.metadata(id).connection, ConnectionState::Disconnected);
    QSignalSpy changes(&acquisition, &striptool::AcquisitionManager::channelMetadataChanged);
    provider.publishConnection(id, ConnectionState::Connected);
    QCOMPARE(changes.count(), 1);
    QCOMPARE(qvariant_cast<striptool::ChannelMetadata>(changes.first().at(1)).connection,
             ConnectionState::Connected);
  }
  void acquisitionTracksReconnectMetadataAndTimestamps() {
    FakeChannelProvider provider;
    striptool::AcquisitionManager acquisition(&provider);
    acquisition.setRefreshInterval(std::chrono::milliseconds(400));
    QCOMPARE(acquisition.refreshInterval(), std::chrono::milliseconds(400));
    acquisition.setStaleAfter(std::chrono::milliseconds(10));
    const auto id = acquisition.addChannel(QStringLiteral("test:pv"), 2);
    QCOMPARE(acquisition.metadata(id).connection, striptool::ConnectionState::Connecting);
    provider.publishConnection(id, striptool::ConnectionState::Connected);
    QCOMPARE(acquisition.metadata(id).connection, striptool::ConnectionState::Connected);
    striptool::ChannelMetadata metadata;
    metadata.connection = striptool::ConnectionState::Connected;
    metadata.units = "A";
    metadata.precision = 3;
    metadata.displayMinimum = -2.0;
    metadata.displayMaximum = 2.0;
    provider.publishMetadata(id, metadata);
    QCOMPARE(QString::fromStdString(acquisition.metadata(id).units), QStringLiteral("A"));
    provider.publishDescription(id, QStringLiteral("Power supply current"));
    QCOMPARE(acquisition.metadata(id).description, std::string("Power supply current"));
    provider.publishMetadata(id, metadata);
    QCOMPARE(acquisition.metadata(id).description, std::string("Power supply current"));

    const auto now = std::chrono::system_clock::now();
    provider.publishSample(id, {now, 1.5, 2, 1});
    QCOMPARE(acquisition.buffer(id)->size(), std::size_t{1});
    QCOMPARE(acquisition.buffer(id)->latest()->timestamp, now);
    QCOMPARE(acquisition.buffer(id)->latest()->value, 1.5);
    QCOMPARE(acquisition.buffer(id)->latest()->status, std::uint16_t{2});
    QCOMPARE(acquisition.buffer(id)->latest()->severity, std::uint16_t{1});
    QCOMPARE(acquisition.metadata(id).lastUpdate.value(), now);
    provider.publishSample(id, {now + std::chrono::seconds(1), 2.5, 0, 0});
    provider.publishSample(id, {now + std::chrono::seconds(2), 3.5, 0, 0});
    QCOMPARE(acquisition.buffer(id)->size(), std::size_t{2});
    QCOMPARE(acquisition.buffer(id)->samples().front().value, 2.5);
    acquisition.setBufferCapacity(1);
    QCOMPARE(acquisition.buffer(id)->size(), std::size_t{1});
    QCOMPARE(acquisition.buffer(id)->latest()->value, 3.5);

    provider.publishConnection(id, striptool::ConnectionState::Disconnected);
    QCOMPARE(acquisition.metadata(id).connection, striptool::ConnectionState::Disconnected);
    provider.publishConnection(id, striptool::ConnectionState::Connected);
    QCOMPARE(acquisition.metadata(id).connection, striptool::ConnectionState::Connected);
  }
  void nonFiniteDisplayLimitsFallBackToFiniteRange() {
    striptool::ChannelAccessProvider provider;
    striptool::AcquisitionManager acquisition(&provider);
    const auto id = acquisition.addChannel(QStringLiteral("QTST:LIMITS:NONFINITE"), 100);
    using Access = striptool::ChannelAccessProviderTestAccess;
    const double nan = std::numeric_limits<double>::quiet_NaN();
    const double inf = std::numeric_limits<double>::infinity();
    struct Case {
      double lowDisplay, highDisplay, lowControl, highControl, value, low, high;
    };
    for (const Case& c : {Case{-5, 5, 0, 1, 0, -5, 5},          // finite: unchanged
                          Case{0, nan, 1, 4, 2, 1, 4},          // NaN display limit
                          Case{-inf, inf, nan, 0, 10, 9, 11},   // no usable limits
                          Case{nan, nan, nan, nan, nan, -100, 100}}) {
      dbr_ctrl_double control{};
      std::strcpy(control.units, "mm");
      control.lower_disp_limit = c.lowDisplay;
      control.upper_disp_limit = c.highDisplay;
      control.lower_ctrl_limit = c.lowControl;
      control.upper_ctrl_limit = c.highControl;
      control.value = c.value;
      Access::control(provider, id, control);
      QTRY_VERIFY(acquisition.metadata(id).displayMinimum == c.low &&
                  acquisition.metadata(id).displayMaximum == c.high);
    }
  }
  void unterminatedChannelAccessStringsStayInBounds() {
    striptool::ChannelAccessProvider provider;
    striptool::AcquisitionManager acquisition(&provider);
    const auto id = acquisition.addChannel(QStringLiteral("QTST:STRINGS:UNTERMINATED"), 100);
    using Access = striptool::ChannelAccessProviderTestAccess;
    // A non-EPICS server may fill a string field without a NUL. The display
    // limits after units and the bytes after DESC contain no NUL, so an
    // unbounded read picks them up.
    dbr_ctrl_double control{};
    std::memset(control.units, 'u', sizeof control.units);
    control.upper_disp_limit = 0.1;
    control.lower_disp_limit = -0.1;
    Access::control(provider, id, control);
    QTRY_COMPARE(QString::fromStdString(acquisition.metadata(id).units),
                 QString(int(sizeof control.units), QLatin1Char('u')));
    struct { dbr_string_t text; char after[8]; } description{};
    std::memset(description.text, 'd', sizeof description.text);
    std::memset(description.after, 'x', sizeof description.after - 1);
    Access::description(provider, id, description.text);
    QTRY_COMPARE(QString::fromStdString(acquisition.metadata(id).description),
                 QString(int(sizeof description.text), QLatin1Char('d')));
  }
  void acquisitionShutdownDisconnectsActiveChannels() {
    FakeChannelProvider provider;
    {
      striptool::AcquisitionManager acquisition(&provider);
      acquisition.addChannel(QStringLiteral("one"));
      acquisition.addChannel(QStringLiteral("two"));
      QCOMPARE(provider.names.size(), 2);
    }
    QVERIFY(provider.names.isEmpty());
  }
  void samplingAndRefreshCadencesRemainIndependent() {
    FakeChannelProvider provider;
    striptool::AcquisitionManager acquisition(&provider);
    acquisition.setRefreshInterval(std::chrono::milliseconds(45));
    const auto id = acquisition.addChannel(QStringLiteral("timing:test"), 64);
    provider.publishConnection(id, striptool::ConnectionState::Connected);
    QSignalSpy refreshes(&acquisition,
                         &striptool::AcquisitionManager::displayRefreshRequested);
    const auto base = std::chrono::system_clock::from_time_t(1000);
    for (int i = 0; i < 1000; ++i)
      provider.publishSample(id, {base + std::chrono::microseconds(i), double(i),
                                  static_cast<std::uint16_t>(i % 7),
                                  static_cast<std::uint16_t>(i % 4)});
    QCOMPARE(acquisition.buffer(id)->size(), std::size_t{64});
    QCOMPARE(acquisition.buffer(id)->samples().front().value, 936.0);
    QCOMPARE(acquisition.buffer(id)->latest()->timestamp,
             base + std::chrono::microseconds(999));
    QCOMPARE(acquisition.buffer(id)->latest()->status, std::uint16_t{5});
    QCOMPARE(acquisition.buffer(id)->latest()->severity, std::uint16_t{3});
    QTest::qWait(115);
    QVERIFY(refreshes.count() >= 2);
    QCOMPARE(acquisition.buffer(id)->size(), std::size_t{64});
  }
  void staleStatusKeepsUnchangedValuePlotable() {
    FakeChannelProvider provider;
    striptool::AcquisitionManager acquisition(&provider);
    acquisition.setStaleAfter(std::chrono::milliseconds(0));
    const auto id = acquisition.addChannel(QStringLiteral("test:stale"));
    provider.publishConnection(id, striptool::ConnectionState::Connected);
    provider.publishSample(id, {std::chrono::system_clock::now() - std::chrono::seconds(1),
                                1.0, 0, 0});
    QSignalSpy metadataSpy(&acquisition,
                           &striptool::AcquisitionManager::channelMetadataChanged);
    acquisition.checkStaleNow();
    QCOMPARE(acquisition.metadata(id).connection, striptool::ConnectionState::Stale);
    QCOMPARE(acquisition.buffer(id)->size(), std::size_t{1});
    QVERIFY(acquisition.buffer(id)->latest()->plotable);
    QCOMPARE(acquisition.buffer(id)->latest()->value, 1.0);
    QVERIFY(metadataSpy.count() >= 1);
  }
  void disconnectedChannelDoesNotRepeatOldSamples() {
    FakeChannelProvider provider;
    striptool::AcquisitionManager acquisition(&provider);
    const auto id = acquisition.addChannel(QStringLiteral("test:disconnect"));
    provider.publishConnection(id, striptool::ConnectionState::Connected);
    provider.publishSample(id, {std::chrono::system_clock::now(), 42.0, 0, 0});
    QCOMPARE(acquisition.buffer(id)->size(), std::size_t{1});
    provider.publishConnection(id, striptool::ConnectionState::Disconnected);
    QCOMPARE(acquisition.buffer(id)->size(), std::size_t{2});
    QVERIFY(!acquisition.buffer(id)->latest()->plotable);
    provider.publishConnection(id, striptool::ConnectionState::Connected);
    provider.publishSample(id, {std::chrono::system_clock::now(), 43.0, 0, 0});
    QCOMPARE(acquisition.buffer(id)->size(), std::size_t{3});
    QVERIFY(acquisition.buffer(id)->latest()->plotable);
    acquisition.clearSamples();
    QVERIFY(acquisition.buffer(id)->empty());
  }
  void liveSamplesClearErrorAndLaterOutageEndsTrace() {
    using striptool::ConnectionState;
    FakeChannelProvider provider;
    striptool::AcquisitionManager acquisition(&provider);
    const auto id = acquisition.addChannel(QStringLiteral("test:error"));
    const auto now = std::chrono::system_clock::now();
    provider.publishConnection(id, ConnectionState::Connected);
    provider.publishSample(id, {now, 1.0, 0, 0});
    // A failed monitor read, e.g. read access revoked, reports Error.
    provider.publishConnection(id, ConnectionState::Error);
    QCOMPARE(acquisition.metadata(id).connection, ConnectionState::Error);
    QVERIFY(!acquisition.buffer(id)->latest()->plotable);
    QSignalSpy metadataSpy(&acquisition,
                           &striptool::AcquisitionManager::channelMetadataChanged);
    provider.publishSample(id, {now + std::chrono::seconds(1), 0.0, 0, 0, false});
    QCOMPARE(acquisition.metadata(id).connection, ConnectionState::Error);
    QCOMPARE(metadataSpy.count(), 0);
    // Values flow again once the server can deliver them.
    provider.publishSample(id, {now + std::chrono::seconds(2), 2.0, 0, 0});
    provider.publishSample(id, {now + std::chrono::seconds(3), 3.0, 0, 0});
    QCOMPARE(acquisition.metadata(id).connection, ConnectionState::Connected);
    QCOMPARE(acquisition.metadata(id).statusMessage, std::string("Connected"));
    QCOMPARE(metadataSpy.count(), 1);
    QCOMPARE(qvariant_cast<striptool::ChannelMetadata>(metadataSpy.last().at(1)).connection,
             ConnectionState::Connected);
    // A later outage must not hold the last value as if it were current.
    auto size = acquisition.buffer(id)->size();
    provider.publishConnection(id, ConnectionState::Disconnected);
    QCOMPARE(acquisition.buffer(id)->size(), size + 1);
    QVERIFY(!acquisition.buffer(id)->latest()->plotable);
    // A trace already broken by an explicit gap gets no second one.
    provider.publishConnection(id, ConnectionState::Connected);
    provider.publishSample(id, {now + std::chrono::seconds(4), 4.0, 0, 0});
    provider.publishSample(id, {now + std::chrono::seconds(5), 0.0, 0, 0, false});
    size = acquisition.buffer(id)->size();
    provider.publishConnection(id, ConnectionState::Disconnected);
    QCOMPARE(acquisition.buffer(id)->size(), size);
    QVERIFY(!acquisition.buffer(id)->latest()->plotable);
  }
  void cpuUsageIsASeparateLocalProvider() {
    striptool::CpuUsageProvider provider;
    provider.setSampleInterval(std::chrono::milliseconds(125));
    QCOMPARE(provider.sampleInterval(), std::chrono::milliseconds(125));
    const auto id = provider.connectChannel(QStringLiteral("CPU_Usage"));
    QSignalSpy samples(&provider, &striptool::ChannelProvider::sampleReceived);
    QTRY_VERIFY_WITH_TIMEOUT(samples.count() >= 1, 500);
    const auto sample = qvariant_cast<striptool::Sample>(samples.last().at(1));
    QVERIFY(sample.value >= 0.0 && sample.value <= 100.0);
    provider.disconnectChannel(id);
  }
  void cpuUsageExcludesIdleWallTime() {
    striptool::CpuUsageProvider provider;
    provider.setSampleInterval(std::chrono::hours(1));
    const auto id = provider.connectChannel(QStringLiteral("CPU_Usage"));
    QSignalSpy samples(&provider, &striptool::ChannelProvider::sampleReceived);
    provider.sampleNow();
    // Sleep without processing events so this measures a truly idle interval.
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    provider.sampleNow();
    QCOMPARE(samples.count(), 2);
    const auto sample = qvariant_cast<striptool::Sample>(samples.last().at(1));
    QVERIFY2(sample.value < 50.0, "Sleeping must not count as process CPU time");
    provider.disconnectChannel(id);
  }
  void liveReadingSupersedesAllArchiveDuplicates() {
    const auto t = std::chrono::system_clock::time_point{};
    const std::vector<striptool::Sample> archive{{t, 1}, {t, 2}, {t, 3}};
    const std::vector<striptool::Sample> live{{t, 0, 0, 0, false}, {t, 4}};
    const auto joined = striptool::joinHistoricalAndLive(archive, live);
    QCOMPARE(joined.size(), live.size());
    QVERIFY(!joined.front().plotable);
    QCOMPARE(joined.back().value, 4.0);
  }
  void plotDataSelectionAndHistoryJoinAreToolkitNeutral() {
    const auto base = std::chrono::system_clock::time_point{};
    std::vector<striptool::Sample> live{
        {base + std::chrono::seconds(2), 20.0, 0, 0},
        {base + std::chrono::seconds(3), 30.0, 0, 0}};
    std::vector<striptool::Sample> history{
        {base, 0.0, 0, 0},
        {base + std::chrono::seconds(1), 10.0, 0, 0},
        {base + std::chrono::seconds(2), -1.0, 0, 0}};
    const auto joined = striptool::joinHistoricalAndLive(history, live);
    QCOMPARE(joined.size(), std::size_t{4});
    QCOMPARE(joined[2].value, 20.0);
    const auto selected = striptool::selectSamples(
        joined, base + std::chrono::seconds(1),
        base + std::chrono::seconds(2), 10);
    QCOMPARE(selected.size(), std::size_t{2});
    QCOMPARE(striptool::plotValue(100.0, striptool::ScaleMode::Log10), 2.0);
    QVERIFY(std::isnan(striptool::plotValue(-1.0, striptool::ScaleMode::Log10)));
  }
  void plotWidgetSupportsViewAndAnnotationOperations() {
    auto model = striptool::makeDefaultModel();
    model.timing.timespanSeconds = 10;
    model.curves[0].name = "linear";
    model.curves[0].nameSet = true;
    model.curves[0].minimum = 0;
    model.curves[0].maximum = 10;
    model.curves[0].minimumSet = true;
    model.curves[0].maximumSet = true;
    model.curves[1].name = "log";
    model.curves[1].nameSet = true;
    model.curves[1].scale = striptool::ScaleMode::Log10;
    model.curves[1].minimum = 1;
    model.curves[1].maximum = 1000;
    model.curves[1].minimumSet = true;
    model.curves[1].maximumSet = true;
    const auto base = std::chrono::system_clock::now();
    striptool::PlotWidget plot;
    plot.resize(800, 500);
    plot.setModel(model);
    plot.setCurveSamples(0, {{base, 0, 0, 0},
                             {base + std::chrono::seconds(10), 10, 0, 0}});
    plot.setCurveSamples(1, {{base, 1, 0, 0},
                             {base + std::chrono::seconds(5), 10, 0, 0},
                             {base + std::chrono::seconds(10), 1000, 0, 0}});
    plot.resetVerticalView();
    QCOMPARE(plot.valueRange(1).minimum, 0.0);
    QCOMPARE(plot.valueRange(1).maximum, 3.0);
    const auto original = plot.visibleTimeRange();
    plot.setPaused(true);
    plot.pan(-0.5);
    QVERIFY(plot.visibleTimeRange().start < original.start);
    plot.zoom(0.5);
    QVERIFY(plot.visibleTimeRange().end - plot.visibleTimeRange().start <
            original.end - original.start);
    plot.resetView();
    QVERIFY(plot.autoScroll());
    const int annotation = plot.addAnnotation({base, 5.0, "event"});
    QCOMPARE(annotation, 0);
    QCOMPARE(plot.selectedAnnotation(), 0);
    QVERIFY(plot.updateAnnotation(0, {base, 6.0, "edited"}));
    QVERIFY(plot.removeAnnotation(0));
    QCOMPARE(plot.selectedAnnotation(), -1);
  }
  void liveAndHistoricalTracesRenderAsStepsWithoutCrossingGaps() {
    auto model = striptool::makeDefaultModel();
    model.colors.background = {65535, 65535, 65535, 65535};
    model.colors.curves[0] = {0, 0, 65535, 65535};
    model.graph.lineWidth = 3;
    model.curves[0].name = "step:test";
    model.curves[0].nameSet = true;
    model.curves[0].minimum = 0.0;
    model.curves[0].maximum = 10.0;
    model.curves[0].minimumSet = true;
    model.curves[0].maximumSet = true;
    const auto base = std::chrono::system_clock::from_time_t(1000);
    striptool::PlotWidget plot;
    plot.resize(800, 500);
    plot.setModel(model);
    plot.setCurveSamples(0, {{base, 2.0, 0, 0},
                             {base + std::chrono::seconds(5), 8.0, 0, 0}});
    plot.joinHistoricalSamples(0, {
        {base - std::chrono::seconds(10), 7.0, 0, 0},
        {base - std::chrono::seconds(5), 0.0, 0, 0, false}});
    plot.setVisibleTimeRange({base - std::chrono::seconds(10),
                              base + std::chrono::seconds(10)});
    plot.resetVerticalView();
    QImage image(plot.size(), QImage::Format_ARGB32_Premultiplied);
    image.fill(Qt::white);
    plot.render(&image);

    const auto hasBlueNear = [&image](int centerX, int centerY) {
      for (int y = centerY - 3; y <= centerY + 3; ++y)
        for (int x = centerX - 3; x <= centerX + 3; ++x) {
          const QColor pixel = image.pixelColor(x, y);
          if (pixel.blue() > 150 && pixel.red() < 100) return true;
        }
      return false;
    };
    int left = -1;
    int right = -1;
    int top = -1;
    int bottom = -1;
    for (int x = 0; x < plot.width(); ++x)
      if (plot.isInPlot(QPoint(x, plot.height() / 2))) {
        if (left < 0) left = x;
        right = x;
      }
    for (int y = 0; y < plot.height(); ++y)
      if (plot.isInPlot(QPoint((left + right) / 2, y))) {
        if (top < 0) top = y;
        bottom = y;
      }
    const auto xAt = [left, right](double fraction) {
      return int(std::lround(left + (right - left) * fraction));
    };
    const auto yAt = [top, bottom](double value) {
      return int(std::lround(bottom - (bottom - top) * value / 10.0));
    };
    QVERIFY(!hasBlueNear(xAt(0.375), yAt(7.0))); // no step across the gap
    QVERIFY(hasBlueNear(xAt(0.625), yAt(2.0)));  // held live value
    QVERIFY(!hasBlueNear(xAt(0.625), yAt(5.0))); // not a diagonal interpolation

    model.curves[0].scale = striptool::ScaleMode::Log10;
    model.curves[0].minimum = 1.0;
    model.curves[0].maximum = 100.0;
    plot.clearSamples();
    plot.setModel(model);
    plot.joinHistoricalSamples(0, {{base, 10.0, 0, 0},
                                    {base + std::chrono::seconds(5), 100.0, 0, 0}});
    plot.setVisibleTimeRange({base, base + std::chrono::seconds(10)});
    image.fill(Qt::white);
    plot.render(&image);
    QVERIFY(hasBlueNear(xAt(0.125), yAt(5.0)) ||
            hasBlueNear(xAt(0.125), yAt(10.0)));
  }
  void evictedLiveSamplesBreakArchivedHold() {
    auto model = striptool::makeDefaultModel();
    model.colors.background = {65535, 65535, 65535, 65535};
    model.colors.curves[0] = {0, 0, 65535, 65535};
    model.graph.lineWidth = 3;
    model.curves[0].name = "evicted:test";
    model.curves[0].nameSet = true;
    model.timing.numberOfSamples = 20;
    // Archive backfill ends when the PV is added at base. Live updates then
    // arrive every 0.1 s for 25 s, so a 20 sample ring keeps only the last 2 s.
    const auto base = std::chrono::system_clock::from_time_t(1000);
    std::vector<striptool::Sample> archived;
    for (int i = 20; i >= 1; --i)
      archived.push_back({base - std::chrono::seconds(i), i % 2 ? 1000.0 : 990.0, 0, 0});
    striptool::SampleBuffer buffer(20);
    for (int i = 0; i < 250; ++i)
      buffer.append({base + std::chrono::milliseconds(100 * i), double(i % 100), 0, 0});
    const auto oldestLive = buffer.samples().front().timestamp;
    QCOMPARE(oldestLive, base + std::chrono::seconds(23));
    // The archived value may be held until live data began at base, but no
    // sample may be held across the evicted span up to the oldest live one.
    const auto heldAcrossEvictedSpan = [&](const std::vector<striptool::Sample>& samples) {
      for (std::size_t i = 0; i + 1 < samples.size(); ++i)
        if (samples[i].plotable && samples[i].timestamp < oldestLive &&
            samples[i + 1].timestamp > base)
          return true;
      return false;
    };

    striptool::PlotWidget plot;
    plot.resize(800, 500);
    plot.setModel(model);
    // History may be joined after the ring wrapped as well as before.
    plot.setCurveSamples(0, buffer.samples(), buffer.firstEvicted());
    plot.joinHistoricalSamples(0, archived);
    QVERIFY(!heldAcrossEvictedSpan(plot.curveSamples(0)));
    plot.setCurveSamples(0, buffer.samples(), buffer.firstEvicted());
    const auto& samples = plot.curveSamples(0);
    QVERIFY(!heldAcrossEvictedSpan(samples));
    QCOMPARE(samples.size(), archived.size() + buffer.size() + 1);
    const auto marker = std::find_if(samples.begin(), samples.end(),
                                     [](const auto& sample) { return !sample.plotable; });
    QVERIFY(marker != samples.end());
    QCOMPARE(marker->timestamp, base);

    // A view starting inside the evicted span neither draws nor scales to
    // the archived value.
    plot.setVisibleTimeRange({base + std::chrono::seconds(15),
                              base + std::chrono::seconds(25)});
    QVERIFY(plot.valueRange(0).maximum < 100.0);
    QImage image(plot.size(), QImage::Format_ARGB32_Premultiplied);
    image.fill(Qt::white);
    plot.render(&image);
    int left = -1;
    int right = -1;
    for (int x = 0; x < plot.width(); ++x)
      if (plot.isInPlot(QPoint(x, plot.height() / 2))) {
        if (left < 0) left = x;
        right = x;
      }
    const auto traceInColumns = [&](double from, double to) {
      for (int x = int(left + (right - left) * from); x <= int(left + (right - left) * to); ++x)
        for (int y = 0; y < plot.height(); ++y) {
          if (!plot.isInPlot(QPoint(x, y))) continue;
          const QColor pixel = image.pixelColor(x, y);
          if (pixel.blue() > 150 && pixel.red() < 100) return true;
        }
      return false;
    };
    QVERIFY(!traceInColumns(0.02, 0.75));  // evicted span up to 23 s
    QVERIFY(traceInColumns(0.85, 0.95));   // retained live samples

    // PlotWidget::appendSample trims to the configured sample count alike.
    striptool::PlotWidget appended;
    appended.setModel(model);
    appended.joinHistoricalSamples(0, archived);
    for (int i = 0; i < 250; ++i)
      appended.appendSample(0, {base + std::chrono::milliseconds(100 * i),
                                double(i % 100), 0, 0});
    QVERIFY(!heldAcrossEvictedSpan(appended.curveSamples(0)));
  }
  void unevictedLiveSamplesJoinArchiveContinuously() {
    auto model = striptool::makeDefaultModel();
    model.curves[0].name = "unevicted:test";
    model.curves[0].nameSet = true;
    const auto base = std::chrono::system_clock::from_time_t(1000);
    const std::vector<striptool::Sample> archived{
        {base - std::chrono::seconds(2), 990.0, 0, 0},
        {base - std::chrono::seconds(1), 1000.0, 0, 0}};
    striptool::SampleBuffer buffer(1000);
    for (int i = 0; i < 250; ++i)
      buffer.append({base + std::chrono::milliseconds(100 * i), double(i % 100), 0, 0});
    QVERIFY(!buffer.firstEvicted());
    striptool::PlotWidget plot;
    plot.setModel(model);
    plot.joinHistoricalSamples(0, archived);
    plot.setCurveSamples(0, buffer.samples(), buffer.firstEvicted());
    const auto isPlotable = [](const striptool::Sample& sample) { return sample.plotable; };
    // Nothing was evicted: the archived value stays active until the first
    // live update, without a break at the boundary.
    QCOMPARE(plot.curveSamples(0).size(), archived.size() + buffer.size());
    QVERIFY(std::all_of(plot.curveSamples(0).begin(), plot.curveSamples(0).end(),
                        isPlotable));
    QCOMPARE(plot.curveSamples(0)[1].value, 1000.0);
    QCOMPARE(plot.curveSamples(0)[2].timestamp, base);
    plot.setVisibleTimeRange({base - std::chrono::milliseconds(500),
                              base + std::chrono::seconds(5)});
    QCOMPARE(plot.valueRange(0).maximum, 1000.0);

    // Without archived samples an evicted ring needs no break either.
    striptool::SampleBuffer wrapped(20);
    for (int i = 0; i < 250; ++i)
      wrapped.append({base + std::chrono::milliseconds(100 * i), double(i % 100), 0, 0});
    plot.clearCurveSamples(0);
    plot.setCurveSamples(0, wrapped.samples(), wrapped.firstEvicted());
    QCOMPARE(plot.curveSamples(0).size(), wrapped.size());
    QVERIFY(std::all_of(plot.curveSamples(0).begin(), plot.curveSamples(0).end(),
                        isPlotable));
    plot.setVisibleTimeRange({base + std::chrono::seconds(15),
                              base + std::chrono::seconds(25)});
    QVERIFY(plot.valueRange(0).maximum < 100.0);
  }
  void stepTraceStopsAtPresentTime() {
    auto model = striptool::makeDefaultModel();
    model.colors.background = {65535, 65535, 65535, 65535};
    model.colors.curves[0] = {0, 0, 65535, 65535};
    model.graph.lineWidth = 3;
    model.curves[0].name = "present:test";
    model.curves[0].nameSet = true;
    model.curves[0].minimum = 0.0;
    model.curves[0].maximum = 10.0;
    model.curves[0].minimumSet = true;
    model.curves[0].maximumSet = true;
    const auto now = std::chrono::system_clock::now();
    striptool::PlotWidget plot;
    plot.resize(800, 500);
    plot.setModel(model);
    plot.setCurveSamples(0, {{now - std::chrono::seconds(10), 5.0, 0, 0}});
    plot.setVisibleTimeRange({now - std::chrono::seconds(20),
                              now + std::chrono::seconds(20)});
    QImage image(plot.size(), QImage::Format_ARGB32_Premultiplied);
    image.fill(Qt::white);
    plot.render(&image);

    int left = -1;
    int right = -1;
    int top = -1;
    int bottom = -1;
    for (int x = 0; x < plot.width(); ++x)
      if (plot.isInPlot(QPoint(x, plot.height() / 2))) {
        if (left < 0) left = x;
        right = x;
      }
    for (int y = 0; y < plot.height(); ++y)
      if (plot.isInPlot(QPoint((left + right) / 2, y))) {
        if (top < 0) top = y;
        bottom = y;
      }
    const int y = int(std::lround(bottom - (bottom - top) * 0.5));
    const auto hasBlueNear = [&image, y](int centerX) {
      for (int py = y - 3; py <= y + 3; ++py)
        for (int px = centerX - 3; px <= centerX + 3; ++px) {
          const QColor pixel = image.pixelColor(px, py);
          if (pixel.blue() > 150 && pixel.red() < 100) return true;
        }
      return false;
    };
    QVERIFY(hasBlueNear(int(std::lround(left + (right - left) * 0.40))));
    QVERIFY(!hasBlueNear(int(std::lround(left + (right - left) * 0.75))));
  }
  void farOffScaleSpikesKeepBothStepEdges() {
    // Sentinels such as 1e30 or a SCPI overrange of 9.9e37 against fixed
    // limits map to pixel coordinates far beyond the plot. Every excursion,
    // including one held from before the view, must still show both edges
    // without flooding the plot.
    const auto base = std::chrono::system_clock::from_time_t(1000);
    for (const int lineWidth : {1, 2})
      for (const double spike : {1e30, -9.9e37, 1e300,
                                 std::numeric_limits<double>::max()}) {
        const QString context = QStringLiteral("spike %1 at line width %2")
                                    .arg(spike).arg(lineWidth);
        auto model = striptool::makeDefaultModel();
        model.colors.background = {65535, 65535, 65535, 65535};
        model.colors.curves[0] = {0, 0, 65535, 65535};
        model.graph.lineWidth = lineWidth;
        model.curves[0].name = "spike:test";
        model.curves[0].nameSet = true;
        model.curves[0].minimum = 0.0;
        model.curves[0].maximum = 100.0;
        model.curves[0].minimumSet = true;
        model.curves[0].maximumSet = true;
        striptool::PlotWidget plot;
        plot.resize(800, 500);
        plot.setModel(model);
        plot.setCurveSamples(0, {{base - std::chrono::seconds(60), spike, 0, 0},
                                 {base - std::chrono::seconds(20), 50.0, 0, 0},
                                 {base, spike, 0, 0},
                                 {base + std::chrono::seconds(20), 50.0, 0, 0}});
        plot.setVisibleTimeRange({base - std::chrono::seconds(40),
                                  base + std::chrono::seconds(40)});
        plot.resetVerticalView();
        QVERIFY(!plot.autoScaleEnabled());
        QCOMPARE(plot.valueRange(0).minimum, 0.0);
        QCOMPARE(plot.valueRange(0).maximum, 100.0);
        QImage image(plot.size(), QImage::Format_ARGB32_Premultiplied);
        image.fill(Qt::white);
        plot.render(&image);

        int left = -1;
        int right = -1;
        int top = -1;
        int bottom = -1;
        for (int x = 0; x < plot.width(); ++x)
          if (plot.isInPlot(QPoint(x, plot.height() / 2))) {
            if (left < 0) left = x;
            right = x;
          }
        for (int y = 0; y < plot.height(); ++y)
          if (plot.isInPlot(QPoint((left + right) / 2, y))) {
            if (top < 0) top = y;
            bottom = y;
          }
        // Trace pixels in the plot of the tallest column near a fraction.
        const auto tallestColumn = [&](double fraction) {
          const int center = int(std::lround(left + (right - left) * fraction));
          int tallest = 0;
          for (int x = center - 3; x <= center + 3; ++x) {
            int count = 0;
            for (int y = top; y <= bottom; ++y) {
              const QColor pixel = image.pixelColor(x, y);
              if (pixel.blue() > 150 && pixel.red() < 100) ++count;
            }
            tallest = std::max(tallest, count);
          }
          return tallest;
        };
        // Edges leave or rejoin 50 at -20 s, 0 s and +20 s; each spans from
        // the middle of the plot to its top or bottom.
        for (const double edge : {0.25, 0.5, 0.75})
          QVERIFY2(tallestColumn(edge) >= (bottom - top) / 2 - 4,
                   qPrintable(context + QStringLiteral(", edge at %1").arg(edge)));
        // Between them the trace is off scale or one horizontal line.
        for (const double level : {0.125, 0.375, 0.625, 0.875})
          QVERIFY2(tallestColumn(level) <= lineWidth + 1,
                   qPrintable(context + QStringLiteral(", level at %1").arg(level)));
      }
  }
  void hugeFiniteSamplesDrawInsidePlot() {
    // Automatic ranges around values near DBL_MAX are finite, but their
    // offsets times the plot height overflow. A lone DBL_MAX sample sits on
    // the top edge of its padded range and a constant 1e307 in the middle;
    // both traces must still be drawn there.
    const auto base = std::chrono::system_clock::from_time_t(1000);
    for (const int lineWidth : {1, 2})
      for (const bool lone : {true, false}) {
        const QString context = QStringLiteral("%1 at line width %2")
                                    .arg(lone ? QStringLiteral("lone DBL_MAX")
                                              : QStringLiteral("constant 1e307"))
                                    .arg(lineWidth);
        auto model = striptool::makeDefaultModel();
        model.colors.background = {65535, 65535, 65535, 65535};
        model.colors.curves[0] = {0, 0, 65535, 65535};
        model.graph.lineWidth = lineWidth;
        model.curves[0].name = "huge:test";
        model.curves[0].nameSet = true;
        striptool::PlotWidget plot;
        plot.resize(800, 500);
        plot.setModel(model);
        std::vector<striptool::Sample> samples;
        if (lone) {
          samples.push_back({base - std::chrono::seconds(20),
                             std::numeric_limits<double>::max(), 0, 0});
        } else {
          for (int second = -20; second <= 20; second += 5)
            samples.push_back({base + std::chrono::seconds(second), 1e307, 0, 0});
        }
        plot.setCurveSamples(0, samples);
        plot.setVisibleTimeRange({base - std::chrono::seconds(20),
                                  base + std::chrono::seconds(20)});
        QVERIFY(plot.autoScaleEnabled());
        const auto range = plot.valueRange(0);
        QVERIFY2(std::isfinite(range.minimum) && std::isfinite(range.maximum),
                 qPrintable(context));
        QImage image(plot.size(), QImage::Format_ARGB32_Premultiplied);
        image.fill(Qt::white);
        plot.render(&image);

        int left = -1;
        int right = -1;
        int top = -1;
        int bottom = -1;
        for (int x = 0; x < plot.width(); ++x)
          if (plot.isInPlot(QPoint(x, plot.height() / 2))) {
            if (left < 0) left = x;
            right = x;
          }
        for (int y = 0; y < plot.height(); ++y)
          if (plot.isInPlot(QPoint((left + right) / 2, y))) {
            if (top < 0) top = y;
            bottom = y;
          }
        QVERIFY(left >= 0 && top >= 0);
        const int expected = lone ? top : (top + bottom) / 2;
        int traced = 0;
        int nearest = plot.height();
        int farthest = 0;
        for (int y = top; y <= bottom; ++y) {
          const auto* line = reinterpret_cast<const QRgb*>(image.constScanLine(y));
          for (int x = left; x <= right; ++x)
            if (qBlue(line[x]) > 150 && qRed(line[x]) < 100) {
              ++traced;
              nearest = std::min(nearest, std::abs(y - expected));
              farthest = std::max(farthest, std::abs(y - expected));
            }
        }
        // The trace spans the whole view as one horizontal line.
        QVERIFY2(traced >= (right - left) / 2,
                 qPrintable(context + QStringLiteral(", %1 trace pixels").arg(traced)));
        QVERIFY2(nearest == 0 && farthest <= lineWidth + 1,
                 qPrintable(context + QStringLiteral(", rows %1..%2 from %3")
                                          .arg(nearest).arg(farthest).arg(expected)));
      }
  }
  void extremeRangeYZoomAndPanMoveTheView() {
    // [-1e308, 1e308] is finite, but its span overflows a double. Y zoom and
    // pan must still scale and shift it, from configured limits and from an
    // automatic range, instead of leaving it unchanged.
    const auto now = std::chrono::system_clock::now();
    for (const bool automatic : {false, true})
      for (const bool zoomFirst : {true, false}) {
        const QString context = QStringLiteral("%1 range, %2 first")
                                    .arg(automatic ? QStringLiteral("automatic")
                                                   : QStringLiteral("configured"))
                                    .arg(zoomFirst ? QStringLiteral("zoom")
                                                   : QStringLiteral("pan"));
        auto model = striptool::makeDefaultModel();
        model.curves[0].name = "extreme:test";
        model.curves[0].nameSet = true;
        if (!automatic) {
          model.curves[0].minimum = -1e308;
          model.curves[0].maximum = 1e308;
        }
        striptool::PlotWidget plot;
        plot.resize(800, 500);
        plot.setModel(model);
        if (automatic) {
          plot.setCurveSamples(0, {{now - std::chrono::seconds(1), -1e308, 0, 0},
                                   {now, 1e308, 0, 0}});
          plot.setVisibleTimeRange({now - std::chrono::seconds(10),
                                    now + std::chrono::seconds(10)});
          QVERIFY2(plot.autoScaleEnabled(), qPrintable(context));
        } else {
          plot.resetVerticalView();
        }
        auto range = plot.valueRange(0);
        QVERIFY2(range.minimum == -1e308 && range.maximum == 1e308,
                 qPrintable(context));
        if (zoomFirst) {
          plot.zoomY(0.5);
          range = plot.valueRange(0);
          QVERIFY2(qFuzzyCompare(range.minimum, -5e307) &&
                       qFuzzyCompare(range.maximum, 5e307),
                   qPrintable(context + QStringLiteral(", zoomed to [%1, %2]")
                                            .arg(range.minimum).arg(range.maximum)));
        } else {
          plot.panY(0.05);
          range = plot.valueRange(0);
          QVERIFY2(qFuzzyCompare(range.minimum, -9e307) &&
                       qFuzzyCompare(range.maximum, 1.1e308),
                   qPrintable(context + QStringLiteral(", panned to [%1, %2]")
                                            .arg(range.minimum).arg(range.maximum)));
          // The panned span still overflows; zooming it keeps its center.
          plot.zoomY(0.5);
          range = plot.valueRange(0);
          QVERIFY2(qFuzzyCompare(range.minimum, -4e307) &&
                       qFuzzyCompare(range.maximum, 6e307),
                   qPrintable(context + QStringLiteral(", zoomed to [%1, %2]")
                                            .arg(range.minimum).arg(range.maximum)));
        }
        QVERIFY2(!plot.autoScaleEnabled(), qPrintable(context));
        // Zooming out past DBL_MAX is still rejected and keeps the view.
        const auto kept = plot.valueRange(0);
        plot.zoomY(1e300);
        range = plot.valueRange(0);
        QVERIFY2(range.minimum == kept.minimum && range.maximum == kept.maximum,
                 qPrintable(context));
        // The next update keeps the manual range instead of the configured one.
        plot.setCurveSamples(0, {{now, 0.0, 0, 0}});
        range = plot.valueRange(0);
        QVERIFY2(range.minimum == kept.minimum && range.maximum == kept.maximum,
                 qPrintable(context + QStringLiteral(", after update [%1, %2]")
                                          .arg(range.minimum).arg(range.maximum)));
      }
  }
  void mouseWheelZoomKeepsPointerTimestampFixed() {
    auto model = striptool::makeDefaultModel();
    model.curves[0].name = "wheel:test";
    model.curves[0].nameSet = true;
    model.curves[0].minimum = 0.0;
    model.curves[0].maximum = 10.0;
    model.curves[0].minimumSet = true;
    model.curves[0].maximumSet = true;
    striptool::PlotWidget plot;
    plot.resize(800, 500);
    plot.setModel(model);
    const auto base = std::chrono::system_clock::from_time_t(1000);
    plot.setVisibleTimeRange({base, base + std::chrono::seconds(100)});

    int left = -1;
    int right = -1;
    for (int x = 0; x < plot.width(); ++x) {
      if (!plot.isInPlot(QPoint(x, plot.height() / 2))) continue;
      if (left < 0) left = x;
      right = x;
    }
    QVERIFY(left >= 0);
    QVERIFY(right > left);
    const QPoint position(left + (right - left) / 4, plot.height() / 2);
    const double fraction = double(position.x() - left) / (right - left);
    const auto anchorBefore = plot.visibleTimeRange().start +
        std::chrono::duration_cast<std::chrono::system_clock::duration>(
            std::chrono::duration<double>(100.0 * fraction));

#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
    QWheelEvent wheel(QPointF(position), QPointF(plot.mapToGlobal(position)),
                      QPoint(), QPoint(0, 120), Qt::NoButton, Qt::NoModifier,
                      Qt::NoScrollPhase, false);
#else
    QWheelEvent wheel(QPointF(position), QPointF(plot.mapToGlobal(position)),
                      QPoint(), QPoint(0, 120), Qt::NoButton, Qt::NoModifier,
                      Qt::NoScrollPhase, false);
#endif
    QApplication::sendEvent(&plot, &wheel);

    const auto zoomed = plot.visibleTimeRange();
    const double zoomedSeconds = std::chrono::duration<double>(
        zoomed.end - zoomed.start).count();
    QVERIFY(std::abs(zoomedSeconds - 80.0) < 1e-6);
    const auto anchorAfter = zoomed.start +
        std::chrono::duration_cast<std::chrono::system_clock::duration>(
            std::chrono::duration<double>(zoomedSeconds * fraction));
    const double anchorShift = std::abs(std::chrono::duration<double>(
        anchorAfter - anchorBefore).count());
    QVERIFY2(anchorShift < 0.001,
             "Mouse-wheel zoom moved the timestamp under the pointer");
  }
  void fineWheelDeltasZoomInProportionToTheNotch() {
    // High-resolution wheels and touchpads split one 120-unit notch into
    // several smaller events; together they must zoom exactly one step.
    auto model = striptool::makeDefaultModel();
    model.curves[0].name = "wheel:fine";
    model.curves[0].nameSet = true;
    striptool::PlotWidget plot;
    plot.resize(800, 500);
    plot.setModel(model);
    const auto base = std::chrono::system_clock::from_time_t(1000);
    plot.setVisibleTimeRange({base, base + std::chrono::seconds(300)});

    const QPoint inside(plot.width() / 2, plot.height() / 2);
    const QPoint outside(0, plot.height() / 2);
    QVERIFY(plot.isInPlot(inside));
    QVERIFY(!plot.isInPlot(outside));
    auto turn = [&plot](const QPoint& position, int delta, int events) {
      for (int i = 0; i < events; ++i) {
        QWheelEvent wheel(QPointF(position), QPointF(plot.mapToGlobal(position)),
                          QPoint(), QPoint(0, delta), Qt::NoButton, Qt::NoModifier,
                          Qt::NoScrollPhase, false);
        QApplication::sendEvent(&plot, &wheel);
      }
    };
    auto seconds = [&plot] {
      const auto range = plot.visibleTimeRange();
      return std::chrono::duration<double>(range.end - range.start).count();
    };
    auto near = [](double actual, double expected) {
      return std::abs(actual - expected) <= 1e-6 * expected;
    };

    turn(inside, 15, 8);
    QVERIFY2(near(seconds(), 240.0),
             qPrintable(QStringLiteral("8 x 15 inside: %1 s").arg(seconds(), 0, 'g', 12)));
    turn(inside, -15, 8);
    QVERIFY2(near(seconds(), 300.0),
             qPrintable(QStringLiteral("8 x -15 inside: %1 s").arg(seconds(), 0, 'g', 12)));
    turn(outside, 15, 8);
    QVERIFY2(near(seconds(), 240.0),
             qPrintable(QStringLiteral("8 x 15 outside: %1 s").arg(seconds(), 0, 'g', 12)));
    turn(outside, -4, 30);
    QVERIFY2(near(seconds(), 300.0),
             qPrintable(QStringLiteral("30 x -4 outside: %1 s").arg(seconds(), 0, 'g', 12)));
  }
  void narrowYAxisTicksRemainDistinct() {
    auto model = striptool::makeDefaultModel();
    model.curves[0].name = "S-DCCT:CurrentM";
    model.curves[0].nameSet = true;
    model.curves[0].precision = 2;
    model.curves[0].minimum = 99.991;
    model.curves[0].maximum = 100.009;
    model.curves[0].minimumSet = true;
    model.curves[0].maximumSet = true;
    striptool::PlotWidget plot;
    plot.setModel(model);

    const QStringList labels = plot.yAxisLabels(0);
    QCOMPARE(labels.size(), 6);
    for (int i = 1; i < labels.size(); ++i)
      QVERIFY2(labels[i] != labels[i - 1],
               "A narrow Y-axis range produced duplicate tick labels");
    QVERIFY(labels.front().contains(QLatin1Char('.')));

    plot.resize(800, 500);
    const QFontMetrics metrics(plot.font());
    int widestLabel = 0;
    for (const QString& label : labels)
      widestLabel = std::max(widestLabel, metrics.horizontalAdvance(label));
    const int firstPlotPixel = [&plot] {
      for (int x = 0; x < plot.width(); ++x)
        if (plot.isInPlot(QPoint(x, plot.height() / 2))) return x;
      return -1;
    }();
    QVERIFY(firstPlotPixel >= 22 + 8 + widestLabel + 8);
  }
  void yAxisUsesConciseSignificantDigits() {
    auto model = striptool::makeDefaultModel();
    model.curves[0].nameSet = true;
    model.curves[0].precision = 12;
    model.curves[0].minimum = 0.006;
    model.curves[0].maximum = 199.7957;
    model.curves[0].minimumSet = model.curves[0].maximumSet = true;
    striptool::PlotWidget plot;
    plot.setModel(model);
    QCOMPARE(plot.yAxisLabels(0).front(), QStringLiteral("199.8"));
    for (const auto& label : plot.yAxisLabels(0)) QVERIFY(label.size() <= 6);
    model.curves[0].scale = striptool::ScaleMode::Log10;
    model.curves[0].minimum = 1e-12;
    model.curves[0].maximum = 1e-6;
    plot.setModel(model);
    const auto logarithmic = plot.yAxisLabels(0);
    for (int i = 1; i < logarithmic.size(); ++i) QVERIFY(logarithmic[i] != logarithmic[i - 1]);
    QCOMPARE(logarithmic.back(), QStringLiteral("1e-12"));

    model.curves[0].scale = striptool::ScaleMode::Linear;
    const auto linearLabels = [&](double minimum, double maximum) {
      model.curves[0].minimum = minimum;
      model.curves[0].maximum = maximum;
      plot.setModel(model);
      return plot.yAxisLabels(0);
    };
    QCOMPARE(linearLabels(0, 250000),
             (QStringList{"250000", "200000", "150000", "100000", "50000", "0"}));
    QCOMPARE(linearLabels(12000, 13000),
             (QStringList{"13000", "12800", "12600", "12400", "12200", "12000"}));
    QCOMPARE(linearLabels(-0.02, 0.03),
             (QStringList{"0.03", "0.02", "0.01", "0", "-0.01", "-0.02"}));
    QCOMPARE(linearLabels(-0.05, 0.15),
             (QStringList{"0.15", "0.11", "0.07", "0.03", "-0.01", "-0.05"}));
    QCOMPARE(plot.yAxisLabels(0, 4),
             (QStringList{"0.15", "0.1", "0.05", "0", "-0.05"}));
    QCOMPARE(linearLabels(0.0012, 0.0017).front(), QStringLiteral("0.0017"));
    const auto large = linearLabels(0, 5e9);
    QCOMPARE(large.front(), QStringLiteral("5e+09"));
    for (int i = 1; i < large.size(); ++i) QVERIFY(large[i] != large[i - 1]);
  }
  void gridLinesFollowLabelledTicks() {
    auto model = striptool::makeDefaultModel();
    model.curves[0].name = "S-DCCT:CurrentM";
    model.curves[0].nameSet = true;
    model.curves[0].units = "mA";
    model.curves[0].minimum = 0.006;
    model.curves[0].maximum = 199.7957;
    model.curves[0].minimumSet = model.curves[0].maximumSet = true;
    model.colors.grid = striptool::Rgba16{65535, 0, 65535, 65535};
    striptool::PlotWidget plot;
    plot.resize(800, 500);
    plot.setModel(model);
    const auto end = std::chrono::system_clock::from_time_t(1000000);
    plot.setVisibleTimeRange({end - std::chrono::minutes(5), end});

    // Returns an empty string when every grid line sits on a labelled tick,
    // or midway between ticks for GridMode::All.
    const auto gridMismatch = [&plot](int linesPerTick) -> QString {
      QImage image(plot.size(), QImage::Format_ARGB32_Premultiplied);
      plot.render(&image);
      // Large legends and footers can place the widget's centre outside the
      // plot. Find an interior point with a bounded scan before finding edges.
      QPoint inside(-1, -1);
      for (int y = 0; y < plot.height() && inside.x() < 0;
           y += std::max(1, plot.height() / 20))
        for (int x = 0; x < plot.width(); x += std::max(1, plot.width() / 20))
          if (plot.isInPlot(QPoint(x, y))) { inside = QPoint(x, y); break; }
      if (inside.x() < 0) return QStringLiteral("No plot area found");
      int left = inside.x(), right = left, top = inside.y(), bottom = top;
      while (left > 0 && plot.isInPlot(QPoint(left - 1, inside.y()))) --left;
      while (right + 1 < plot.width() && plot.isInPlot(QPoint(right + 1, inside.y()))) ++right;
      while (top > 0 && plot.isInPlot(QPoint(inside.x(), top - 1))) --top;
      while (bottom + 1 < plot.height() && plot.isInPlot(QPoint(inside.x(), bottom + 1))) ++bottom;
      const auto check = [&](bool vertical, int divisions) -> QString {
        const int from = vertical ? left : top, to = vertical ? right : bottom;
        const int acrossFrom = vertical ? top : left, acrossTo = vertical ? bottom : right;
        QList<int> found, expected;
        for (int p = from + 2; p <= to - 2; ++p) {
          int count = 0;
          for (int q = acrossFrom; q <= acrossTo; ++q)
            if (image.pixelColor(vertical ? p : q, vertical ? q : p) == QColor(255, 0, 255))
              ++count;
          if (count > (acrossTo - acrossFrom) / 4) found.push_back(p);
        }
        for (int i = 1; i < divisions; ++i)
          expected.push_back(qRound(from + double(to - from) * i / divisions));
        bool same = found.size() == expected.size();
        for (int i = 0; same && i < found.size(); ++i)
          same = std::abs(found[i] - expected[i]) <= 1;
        if (same) return {};
        QStringList foundText, expectedText;
        for (int x : found) foundText << QString::number(x);
        for (int x : expected) expectedText << QString::number(x);
        return QStringLiteral("%1 grid at %2, ticks expect %3")
            .arg(vertical ? "Time" : "Value", foundText.join(','), expectedText.join(','));
      };
      const QString time = check(true, plot.timeAxisDivisions() * linesPerTick);
      return time.isEmpty() ? check(false, plot.valueAxisDivisions() * linesPerTick) : time;
    };

    QCOMPARE(plot.timeAxisDivisions(), 5);
    QCOMPARE(plot.valueAxisDivisions(), 5);
    QCOMPARE(plot.xAxisLabels(5).relative, (QStringList{"-5", "-4", "-3", "-2", "-1", "0"}));
    QString mismatch = gridMismatch(1);
    QVERIFY2(mismatch.isEmpty(), qPrintable(mismatch));

    model.graph.xGrid = model.graph.yGrid = striptool::GridMode::All;
    plot.setModel(model);
    mismatch = gridMismatch(2);
    QVERIFY2(mismatch.isEmpty(), qPrintable(mismatch));

    model.graph.xGrid = model.graph.yGrid = striptool::GridMode::Some;
    plot.setModel(model);
    QFont font = plot.font();
    // A point size maps to different pixel heights on offscreen platforms.
    // Use a large pixel font and the minimum layout height to exercise fewer
    // ticks while keeping the grid-alignment assertions unchanged.
    font.setPixelSize(32);
    plot.setFont(font);
    plot.resize(960, plot.minimumHeight());
    plot.setVisibleTimeRange({end - std::chrono::hours(2), end});
    QVERIFY(plot.valueAxisDivisions() < 5);
    mismatch = gridMismatch(1);
    QVERIFY2(mismatch.isEmpty(), qPrintable(mismatch));
  }
  void timeAxisUnitsFollowVisibleDuration() {
    striptool::PlotWidget plot;
    const auto end = std::chrono::system_clock::from_time_t(1000000);
    plot.setVisibleTimeRange({end - std::chrono::seconds(300), end});
    auto labels = plot.xAxisLabels();
    QCOMPARE(labels.relative.front(), QStringLiteral("-5"));
    QCOMPARE(labels.relative.back(), QStringLiteral("0"));
    QVERIFY(labels.caption.startsWith(QStringLiteral("Minutes")));
    QCOMPARE(labels.clock.front().count(QLatin1Char(':')), 2);
    plot.setVisibleTimeRange({end - std::chrono::hours(2), end});
    labels = plot.xAxisLabels();
    QCOMPARE(labels.relative.front(), QStringLiteral("-2"));
    QCOMPARE(labels.relative.back(), QStringLiteral("0"));
    QVERIFY(labels.caption.startsWith(QStringLiteral("Hours")));
    QCOMPARE(labels.clock.front().count(QLatin1Char(':')), 1);
    plot.setVisibleTimeRange({end - std::chrono::hours(48), end});
    labels = plot.xAxisLabels();
    QVERIFY(labels.caption.startsWith(QStringLiteral("Days")));
    QCOMPARE(labels.relative.front(), QStringLiteral("-2"));
    QVERIFY(labels.clock.front() != labels.clock.back());
    plot.setVisibleTimeRange({end - std::chrono::seconds(5), end});
    labels = plot.xAxisLabels();
    QVERIFY(labels.caption.startsWith(QStringLiteral("Seconds")));
    QVERIFY(labels.clock.front().contains(QLatin1Char('.')));
  }
  void autoScrollAndLiveZoomPreserveDuration() {
    auto model = striptool::makeDefaultModel();
    model.curves[0].nameSet = true;
    striptool::PlotWidget plot;
    plot.setModel(model);
    const auto oldEnd = std::chrono::system_clock::now() - std::chrono::hours(1);
    plot.setVisibleTimeRange({oldEnd - std::chrono::hours(2), oldEnd});
    plot.setAutoScroll(true);
    auto range = plot.visibleTimeRange();
    QCOMPARE(range.end - range.start, std::chrono::hours(2));
    QVERIFY(range.end > oldEnd);
    plot.zoom(2.0);
    QVERIFY(plot.autoScroll());
    QCOMPARE(plot.visibleTimeRange().end, range.end);
    const auto checkDuration = [&plot] {
      const auto visible = plot.visibleTimeRange();
      return visible.end - visible.start == std::chrono::hours(4);
    };
    QVERIFY(checkDuration());
    plot.setCurveSamples(0, {{std::chrono::system_clock::now(), 100.0, 0, 0}});
    QVERIFY(checkDuration());
    plot.appendSample(0, {std::chrono::system_clock::now(), 101.0, 0, 0});
    QVERIFY(checkDuration());
    plot.advanceToNow();
    QVERIFY(checkDuration());
    plot.setPaused(true);
    range = plot.visibleTimeRange();
    plot.advanceToNow();
    QCOMPARE(plot.visibleTimeRange().end, range.end);
    plot.setPaused(false);
    QVERIFY(checkDuration());
    QCOMPARE(plot.xAxisLabels().relative.back(), QStringLiteral("0"));
    plot.resetView();
    range = plot.visibleTimeRange();
    QCOMPARE(range.end - range.start, std::chrono::seconds(300));
  }
  void plotAreaIgnoresLatestValueWidth() {
    auto model = striptool::makeDefaultModel();
    model.curves[0].name = "S-DCCT:CurrentM";
    model.curves[0].nameSet = true;
    model.curves[0].precision = 5;
    model.curves[0].minimum = -10;
    model.curves[0].maximum = 220;
    model.curves[0].minimumSet = model.curves[0].maximumSet = true;
    striptool::PlotWidget plot;
    // Exercise value-driven growth beyond the minimum legend width. Small
    // platform fonts can fit every value below that floor, hiding this case.
    QFont font = plot.font();
    font.setPixelSize(24);
    plot.setFont(font);
    plot.resize(960, 400);
    plot.setModel(model);
    plot.resetVerticalView();
    const auto rightEdge = [&plot] {
      int right = plot.width() - 1;
      while (right > 0 && !plot.isInPlot(QPoint(right, plot.height() / 2))) --right;
      return right;
    };
    const auto now = std::chrono::system_clock::now();
    QList<int> edges;
    for (const double value : {197.54456, 197.5, -1.0, 0.0012345, 197.54})
      plot.setCurveSamples(0, {{now, value, 0, 0}}), edges.push_back(rightEdge());
    // A changing value width must not rescale the time axis under the trace.
    // Values within the precision's width never move it; a wider one widens
    // the legend once, and narrower values afterwards keep that width.
    QCOMPARE(edges[1], edges[0]);
    QCOMPARE(edges[2], edges[0]);
    QVERIFY(edges[3] < edges[0]);
    QCOMPARE(edges[4], edges[3]);
  }
  void legendShowsFullValueAndLimits() {
    auto model = striptool::makeDefaultModel();
    model.curves[0].name = "S-INJ:MPS:LifetimeMinutesM:WithAnExtraLongDescriptor";
    model.curves[0].nameSet = true;
    model.curves[0].precision = 12;
    model.curves[0].minimum = -250000;
    model.curves[0].maximum = 250000;
    model.curves[0].minimumSet = model.curves[0].maximumSet = true;
    striptool::PlotWidget plot;
    QFont font = plot.font();
    font.setPointSize(18);
    plot.setFont(font);
    // Wide enough for the value line beyond the cap on names, while the plot
    // keeps its 200 pixel minimum.
    plot.resize(1100, 400);
    plot.setModel(model);
    plot.resetVerticalView();
    plot.setCurveSamples(0, {{std::chrono::system_clock::now(), -123456.789012, 0, 0}});
    int right = plot.width() - 1;
    while (right > 0 && !plot.isInPlot(QPoint(right, plot.height() / 2))) --right;
    const QFontMetrics metrics(plot.font(), &plot);
    const int legendText = plot.width() - right - 25;
    // The name is elided, but the value and limits line is shown in full.
    QVERIFY(legendText < metrics.horizontalAdvance(QString::fromStdString(model.curves[0].name)));
    QVERIFY(legendText >= metrics.horizontalAdvance(
        QStringLiteral("-123456.789012  (-2.5e+05, 2.5e+05)")));
  }
  void legendValueKeepsSixSignificantDigits() {
    // EPICS PREC counts decimal places and defaults to 0, so the latest value
    // keeps at least the legacy %g six significant digits instead of rounding.
    struct Case {
      int precision;
      double value;
      const char* text;
    };
    for (const Case& c : {Case{0, 57.0, "57"}, Case{0, 1234.0, "1234"},
                          Case{2, 21.5, "21.5"}, Case{2, 102.345, "102.345"}}) {
      auto model = striptool::makeDefaultModel();
      model.curves[0].name = "AUDIT:LEGEND";
      model.curves[0].nameSet = true;
      model.curves[0].precision = c.precision;
      striptool::PlotWidget plot;
      plot.resize(800, 500);
      plot.setModel(model);
      plot.show();
      plot.setCurveSamples(0, {{std::chrono::system_clock::now(), c.value, 0, 0}});
      QString value;
      for (int y = 10; y < plot.height() && value.isEmpty(); y += 8) {
        moveWhileDragging(&plot, QPoint(plot.width() - 30, y), Qt::NoButton);
        const QStringList lines = plot.toolTip().split(QLatin1Char('\n'));
        if (lines.size() > 1) value = lines[1].section(QStringLiteral("  "), 0, 0);
      }
      QCOMPARE(value, QString::fromLatin1(c.text));
    }
  }
  void largeFontsExpandPlotMarginsAndLegendRows() {
    auto model = striptool::makeDefaultModel();
    model.curves[0].name = "S-DCCT:CurrentM";
    model.curves[0].nameSet = true;
    model.curves[0].units = "mA";
    model.curves[1].name = "S-INJ:EfficiencyM";
    model.curves[1].nameSet = true;
    model.curves[1].units = "percent";
    striptool::PlotWidget plot;
    QFont font = plot.font();
    font.setPointSize(9);
    plot.setFont(font);
    plot.resize(960, 300);
    plot.setModel(model);
    const auto end = std::chrono::system_clock::now();
    plot.setCurveSamples(0, {{end - std::chrono::hours(2), 0.006, 0, 0}, {end, 197.54456, 0, 0}});
    plot.setCurveSamples(1, {{end - std::chrono::hours(2), 25.0, 0, 0}, {end, 73.851, 0, 0}});
    plot.setVisibleTimeRange({end - std::chrono::hours(2), end});
    const auto bounds = [&plot] {
      int row = 0;
      while (row < plot.height() && !plot.isInPlot(QPoint(plot.width() / 2, row))) ++row;
      if (row == plot.height()) return QRect{};
      int left = 0, right = plot.width() - 1;
      while (!plot.isInPlot(QPoint(left, row))) ++left;
      while (!plot.isInPlot(QPoint(right, row))) --right;
      int bottom = plot.height() - 1;
      while (!plot.isInPlot(QPoint((left + right) / 2, bottom))) --bottom;
      return QRect(left, 0, right - left + 1, bottom + 1);
    };
    const QRect small = bounds();
    const int smallBottomMargin = plot.height() - small.bottom();
    font.setPointSize(18);
    plot.setFont(font);
    const QRect large = bounds();
    QVERIFY(large.isValid());
    QVERIFY(large.left() > small.left());
    QVERIFY(large.right() < small.right());
    QVERIFY(plot.height() - large.bottom() > smallBottomMargin);
    const QFontMetrics metrics(plot.font(), &plot);
    QVERIFY(plot.width() - large.right() >= metrics.horizontalAdvance(QString::fromStdString(model.curves[1].name)) + 36);
    QImage image(plot.size(), QImage::Format_ARGB32_Premultiplied);
    plot.render(&image);
    const QString output = qEnvironmentVariable("QTSTRIPTOOL_VISUAL_OUTPUT");
    if (!output.isEmpty()) {
      const auto directory = std::filesystem::path(output.toStdString()).parent_path();
      QVERIFY(image.save(QString::fromStdString((directory / "large-font.png").string())));
    }
    for (auto& curve : model.curves) curve.nameSet = true;
    plot.setModel(model);
    QVERIFY(plot.height() >= 10 * 2 * metrics.height());
    const auto fullBounds = bounds();
    image = QImage(plot.size(), QImage::Format_ARGB32_Premultiplied);
    plot.render(&image);
    // The rightmost time labels are centred on the axis end, so skip their
    // overhang; anything further right would be legend text.
    int labelOverhang = 0;
    const auto timeLabels = plot.xAxisLabels(plot.timeAxisDivisions());
    for (const auto& labels : {timeLabels.relative, timeLabels.clock})
      for (const QString& label : labels)
        labelOverhang = std::max(labelOverhang, (metrics.horizontalAdvance(label) + 8) / 2 + 1);
    for (int y = fullBounds.bottom() + 6; y < image.height(); ++y)
      for (int x = fullBounds.right() + std::max(12, labelOverhang + 2); x < image.width(); ++x)
        QVERIFY2(image.pixelColor(x, y) == QColor(Qt::white),
                 "Legend text and time labels overlap below the plot");
  }
  void visibleRangeIncludesCrossingSegments() {
    const auto base = std::chrono::system_clock::from_time_t(1000);
    const std::vector<striptool::Sample> crossing{
        {base - std::chrono::seconds(5), 0.0, 0, 0},
        {base + std::chrono::seconds(15), 100.0, 0, 0}};
    const auto linear = striptool::visibleSampleValueRange(
        crossing, base, base + std::chrono::seconds(10),
        striptool::ScaleMode::Linear);
    QVERIFY(linear);
    QCOMPARE(linear->minimum, -1.0);
    QCOMPARE(linear->maximum, 1.0);

    auto disconnected = crossing;
    disconnected[0].plotable = false;
    QVERIFY(!striptool::visibleSampleValueRange(
        disconnected, base, base + std::chrono::seconds(10),
        striptool::ScaleMode::Linear));

    auto logarithmic = crossing;
    logarithmic[0].value = 1.0;
    logarithmic[1].value = 10000.0;
    const auto logRange = striptool::visibleSampleValueRange(
        logarithmic, base, base + std::chrono::seconds(10),
        striptool::ScaleMode::Log10);
    QVERIFY(logRange);
    QCOMPARE(logRange->minimum, -1.0);
    QCOMPARE(logRange->maximum, 1.0);

    auto model = striptool::makeDefaultModel();
    model.curves[0].name = "crossing";
    model.curves[0].nameSet = true;
    striptool::PlotWidget plot;
    plot.setModel(model);
    plot.setCurveSamples(0, crossing);
    plot.setVisibleTimeRange({base, base + std::chrono::seconds(10)});
    QCOMPARE(plot.valueRange(0).minimum, -1.0);
    QCOMPARE(plot.valueRange(0).maximum, 1.0);
  }
  void legendSelectionChangesCursorCurve() {
    auto model = striptool::makeDefaultModel();
    model.curves[0].name = "first:pv";
    model.curves[0].nameSet = true;
    model.curves[1].name = "second:pv";
    model.curves[1].nameSet = true;
    model.curves[1].comment = "Complete channel description";
    striptool::PlotWidget plot;
    plot.resize(800, 500);
    plot.setModel(model);
    plot.show();
    QSignalSpy cursor(&plot, &striptool::PlotWidget::cursorLocationChanged);
    QPoint secondLegend;
    for (int y = 10; y < plot.height(); y += 8) {
      const QPoint point(plot.width() - 30, y);
      moveWhileDragging(&plot, point, Qt::NoButton);
      if (plot.toolTip().contains(QStringLiteral("Complete channel description"))) {
        secondLegend = point;
        break;
      }
    }
    QVERIFY(plot.toolTip().contains(QStringLiteral("Complete channel description")));
    QTest::mouseClick(&plot, Qt::LeftButton, Qt::NoModifier, secondLegend);
    moveWhileDragging(&plot, QPoint(400, 200), Qt::NoButton);
    QVERIFY(!cursor.isEmpty());
    QCOMPARE(cursor.last().at(2).toInt(), 1);
  }
  void plotMouseButtonsSelectMovePanAndShowCommands() {
    auto model = striptool::makeDefaultModel();
    model.curves[0].name = "test:pv";
    model.curves[0].nameSet = true;
    model.curves[0].minimum = 0;
    model.curves[0].maximum = 10;
    model.curves[0].minimumSet = true;
    model.curves[0].maximumSet = true;
    const auto base = std::chrono::system_clock::from_time_t(1000);
    striptool::MainWindow window(model);
    window.resize(900, 620);
    window.show();
    auto* plot = window.plotWidget();
    plot->setVisibleTimeRange({base, base + std::chrono::seconds(100)});
    const QPoint original(440, 280);
    QVERIFY(plot->isInPlot(original));
    const int annotation = plot->addAnnotationAt(original, QStringLiteral("test note"));
    QCOMPARE(annotation, 0);
    plot->selectAnnotation(-1);
    QTest::mouseClick(plot, Qt::LeftButton, Qt::NoModifier, original + QPoint(4, 4));
    QCOMPARE(plot->selectedAnnotation(), 0);
    const auto selectedTime = plot->model().annotations[0].time;
    const auto selectedValue = *plot->model().annotations[0].value;
    QSignalSpy middleSelection(plot, &striptool::PlotWidget::annotationSelectionChanged);
    QTest::mousePress(plot, Qt::MiddleButton, Qt::NoModifier, original + QPoint(4, 4));
    QVERIFY(!middleSelection.isEmpty());
    moveWhileDragging(plot, original + QPoint(44, 34), Qt::MiddleButton);
    QCOMPARE(window.model().annotations[0].time,
             plot->model().annotations[0].time);
    window.controlsWindow()->modelChanged();
    QTest::mouseRelease(plot, Qt::MiddleButton, Qt::NoModifier,
                        original + QPoint(44, 34));
    QVERIFY(plot->model().annotations[0].time > selectedTime);
    QVERIFY(*plot->model().annotations[0].value < selectedValue);
    QCOMPARE(window.model().annotations[0].time, plot->model().annotations[0].time);
    plot->selectAnnotation(-1);
    QTest::mouseClick(plot, Qt::LeftButton, Qt::NoModifier,
                      original + QPoint(44, 34));
    QCOMPARE(plot->selectedAnnotation(), 0);
    QSignalSpy contextRequests(plot, &striptool::PlotWidget::plotContextMenuRequested);
    QTest::mouseClick(plot, Qt::RightButton, Qt::NoModifier, QPoint(500, 300));
    auto* menu = window.findChild<QMenu*>(QStringLiteral("plotContextMenu"));
    QVERIFY(menu);
    QCOMPARE(contextRequests.count(), 0);
    QContextMenuEvent nativeMenu(QContextMenuEvent::Mouse, QPoint(500, 300),
                                 plot->mapToGlobal(QPoint(500, 300)));
    QApplication::sendEvent(plot, &nativeMenu);
    QCOMPARE(contextRequests.count(), 1);
    QVERIFY(nativeMenu.isAccepted());
    QTRY_VERIFY(menu->isVisible());
    QVERIFY(window.findChild<QAction*>(QStringLiteral("newAnnotationAction"))->isEnabled());
    QVERIFY(window.findChild<QAction*>(QStringLiteral("editAnnotationAction"))->isEnabled());
    QVERIFY(window.findChild<QAction*>(QStringLiteral("deleteAnnotationAction"))->isEnabled());
    QVERIFY(menu->actions().contains(window.findChild<QAction*>(QStringLiteral("printAction"))));
    menu->hide();
    QContextMenuEvent keyboardMenu(QContextMenuEvent::Keyboard, QPoint(500, 300),
                                   plot->mapToGlobal(QPoint(500, 300)));
    QApplication::sendEvent(plot, &keyboardMenu);
    QCOMPARE(contextRequests.count(), 2);
    QVERIFY(keyboardMenu.isAccepted());
    QTRY_VERIFY(menu->isVisible());
    menu->hide();
    const auto afterMove = plot->visibleTimeRange();
    QTest::mousePress(plot, Qt::LeftButton, Qt::NoModifier, QPoint(560, 420));
    moveWhileDragging(plot, QPoint(590, 420), Qt::LeftButton);
    QTest::mouseRelease(plot, Qt::LeftButton, Qt::NoModifier, QPoint(590, 420));
    QVERIFY(plot->visibleTimeRange().start < afterMove.start);
    QCOMPARE(plot->selectedAnnotation(), -1);
    model.annotations = window.model().annotations;
    model.curves[0].nameSet = false;
    plot->setModel(model);
    QVERIFY(plot->model().annotations.empty());
    QVERIFY(window.model().annotations.empty());
  }
  void middleDragKeepsLiveViewStableUntilRelease() {
    auto model = striptool::makeDefaultModel();
    model.curves[0].name = "test:pv";
    model.curves[0].nameSet = true;
    striptool::PlotWidget plot;
    plot.resize(800, 500);
    plot.setModel(model);
    plot.show();
    const auto first = std::chrono::system_clock::now() - std::chrono::seconds(10);
    plot.setCurveSamples(0, {{first, 5, 0, 0}});
    const QPoint start(400, 240);
    QVERIFY(plot.addAnnotationAt(start, QStringLiteral("drag me")) >= 0);
    const auto original = plot.visibleTimeRange();
    const auto originalValues = plot.valueRange(0);
    const auto annotationTime = plot.model().annotations[0].time;
    QTest::mousePress(&plot, Qt::MiddleButton, Qt::NoModifier, start + QPoint(4, 4));
    const auto later = first + std::chrono::seconds(20);
    plot.setCurveSamples(0, {{first, 5, 0, 0}, {later, 9, 0, 0}});
    plot.advanceToNow();
    QCOMPARE(plot.visibleTimeRange().end, original.end);
    QCOMPARE(plot.valueRange(0).maximum, originalValues.maximum);
    moveWhileDragging(&plot, start + QPoint(44, 4), Qt::MiddleButton);
    QVERIFY(plot.model().annotations[0].time > annotationTime);
    QTest::mouseRelease(&plot, Qt::MiddleButton, Qt::NoModifier,
                        start + QPoint(44, 4));
    QVERIFY(plot.visibleTimeRange().end > original.end);
    QVERIFY(plot.visibleTimeRange().end < later);
    QCOMPARE(plot.valueRange(0).maximum, originalValues.maximum);
    QVERIFY(plot.autoScroll());
  }
  void removingCurveRemapsAnnotationSelection() {
    auto model = striptool::makeDefaultModel();
    model.curves[0].name = "first";
    model.curves[0].nameSet = true;
    model.curves[1].name = "second";
    model.curves[1].nameSet = true;
    const auto time = std::chrono::system_clock::from_time_t(1000);
    model.annotations = {{time, 1.0, "first note", 0},
                         {time, 2.0, "second note", 1}};
    striptool::PlotWidget plot;
    plot.setModel(model);
    plot.selectAnnotation(1);
    auto changed = model;
    changed.curves[0].nameSet = false;
    plot.setModel(changed);
    QCOMPARE(plot.model().annotations.size(), std::size_t{1});
    QCOMPARE(plot.selectedAnnotation(), 0);
    QCOMPARE(plot.model().annotations[0].text, std::string("second note"));
    plot.setModel(model);
    plot.selectAnnotation(0);
    plot.setModel(changed);
    QCOMPARE(plot.selectedAnnotation(), -1);
  }
  void middleDragStopsAtPlotEdge() {
    auto model = striptool::makeDefaultModel();
    model.curves[0].name = "edge";
    model.curves[0].nameSet = true;
    model.curves[0].minimum = 0;
    model.curves[0].maximum = 10;
    model.curves[0].minimumSet = true;
    model.curves[0].maximumSet = true;
    striptool::PlotWidget plot;
    plot.resize(800, 500);
    plot.setModel(model);
    const auto base = std::chrono::system_clock::from_time_t(1000);
    plot.setVisibleTimeRange({base, base + std::chrono::seconds(100)});
    plot.show();
    QVERIFY(plot.addAnnotationAt(QPoint(615, 200), QStringLiteral("edge")) >= 0);
    const auto originalTime = plot.model().annotations[0].time;
    const auto originalValue = plot.model().annotations[0].value;
    QTest::mousePress(&plot, Qt::MiddleButton, Qt::NoModifier, QPoint(605, 204));
    moveWhileDragging(&plot, QPoint(635, 204), Qt::MiddleButton);
    QCOMPARE(plot.model().annotations[0].time, originalTime);
    QCOMPARE(plot.model().annotations[0].value, originalValue);
    moveWhileDragging(&plot, QPoint(585, 204), Qt::MiddleButton);
    QVERIFY(plot.model().annotations[0].time < originalTime);
    const double movedSeconds = std::chrono::duration<double>(
        originalTime - plot.model().annotations[0].time).count();
    QVERIFY(movedSeconds > 3.0 && movedSeconds < 5.0);
    QTest::mouseRelease(&plot, Qt::MiddleButton, Qt::NoModifier, QPoint(585, 204));
  }
  void plotKeepsCrossingSegmentsAndDoesNotRewindOnLateSamples() {
    auto model = striptool::makeDefaultModel();
    model.curves[0].name = "test:pv";
    model.curves[0].nameSet = true;
    model.curves[0].minimum = 0;
    model.curves[0].maximum = 10;
    model.curves[0].minimumSet = true;
    model.curves[0].maximumSet = true;
    const auto base = std::chrono::system_clock::from_time_t(1000);
    striptool::PlotWidget plot;
    plot.resize(800, 500);
    plot.setModel(model);
    plot.setCurveSamples(0, {{base - std::chrono::seconds(5), 0, 0, 0},
                             {base + std::chrono::seconds(15), 10, 0, 0}});
    plot.setVisibleTimeRange({base, base + std::chrono::seconds(10)});
    plot.resetVerticalView();
    QImage image(plot.size(), QImage::Format_ARGB32_Premultiplied);
    plot.render(&image);
    bool traceAtCenter = false;
    int bottom = plot.height() - 1;
    while (bottom > 0 && !plot.isInPlot(QPoint(plot.width() / 2, bottom))) --bottom;
    for (int y = bottom - 3; y <= bottom + 3; ++y)
      for (int x = 300; x <= 410; ++x) {
        const QColor pixel = image.pixelColor(x, y);
        if (pixel.blue() > 150 && pixel.red() < 100) traceAtCenter = true;
      }
    QVERIFY(traceAtCenter);
    plot.resetView();
    const auto future = std::chrono::system_clock::now() + std::chrono::seconds(10);
    plot.appendSample(0, {future, 5, 0, 0});
    const auto end = plot.visibleTimeRange().end;
    plot.appendSample(0, {future - std::chrono::seconds(5), 6, 0, 0});
    QCOMPARE(plot.visibleTimeRange().end, end);
  }
  void toolbarRightClickUsesFinePanAndZoomSteps() {
    auto model = striptool::makeDefaultModel();
    model.curves[0].name = "linear:test";
    model.curves[0].nameSet = true;
    model.curves[0].minimum = 0;
    model.curves[0].maximum = 100;
    model.curves[0].minimumSet = true;
    model.curves[0].maximumSet = true;
    model.curves[1].name = "log:test";
    model.curves[1].nameSet = true;
    model.curves[1].scale = striptool::ScaleMode::Log10;
    model.curves[1].minimum = 1;
    model.curves[1].maximum = 1000;
    model.curves[1].minimumSet = true;
    model.curves[1].maximumSet = true;
    striptool::MainWindow window(model);
    window.show();
    auto* plot = window.plotWidget();
    const auto base = std::chrono::system_clock::from_time_t(1000);
    plot->setVisibleTimeRange({base, base + std::chrono::seconds(100)});
    auto* panLeft = window.findChild<QToolButton*>(QStringLiteral("panLeftButton"));
    auto* panUp = window.findChild<QToolButton*>(QStringLiteral("panUpButton"));
    auto* panDown = window.findChild<QToolButton*>(QStringLiteral("panDownButton"));
    auto* zoomIn = window.findChild<QToolButton*>(QStringLiteral("zoomInButton"));
    auto* zoomInY = window.findChild<QToolButton*>(QStringLiteral("zoomInYButton"));
    auto* zoomOutY = window.findChild<QToolButton*>(QStringLiteral("zoomOutYButton"));
    QVERIFY(panLeft);
    QVERIFY(panUp);
    QVERIFY(panDown);
    QVERIFY(zoomIn);
    QVERIFY(zoomInY);
    QVERIFY(zoomOutY);
    const auto beforeCancelledStep = plot->visibleTimeRange();
    QTest::mousePress(panLeft, Qt::RightButton, Qt::NoModifier, panLeft->rect().center());
    moveWhileDragging(panLeft, QPoint(-12, panLeft->height() / 2), Qt::RightButton);
    QTest::mouseRelease(panLeft, Qt::RightButton, Qt::NoModifier,
                        QPoint(-12, panLeft->height() / 2));
    QCOMPARE(plot->visibleTimeRange().start, beforeCancelledStep.start);
    QTest::mouseClick(panLeft, Qt::RightButton);
    const double finePan = std::chrono::duration<double>(
        base - plot->visibleTimeRange().start).count();
    QVERIFY(finePan > 4.9 && finePan < 5.1);
    QTest::mouseClick(panLeft, Qt::LeftButton);
    const double coarsePan = std::chrono::duration<double>(
        base - plot->visibleTimeRange().start).count();
    QVERIFY(coarsePan > 54.9 && coarsePan < 55.1);
    QTest::mouseClick(zoomIn, Qt::RightButton);
    const double fineZoom = std::chrono::duration<double>(
        plot->visibleTimeRange().end - plot->visibleTimeRange().start).count();
    QVERIFY(fineZoom > 93.2 && fineZoom < 93.4);
    QTest::mouseClick(zoomIn, Qt::LeftButton);
    const double coarseZoom = std::chrono::duration<double>(
        plot->visibleTimeRange().end - plot->visibleTimeRange().start).count();
    QVERIFY(coarseZoom > 46.6 && coarseZoom < 46.7);
    QTest::mouseClick(panUp, Qt::RightButton);
    QVERIFY(std::abs(plot->valueRange(0).minimum - 5.0) < 1e-9);
    QVERIFY(std::abs(plot->valueRange(1).minimum - 0.15) < 1e-9);
    QTest::mouseClick(panUp, Qt::LeftButton);
    QVERIFY(std::abs(plot->valueRange(0).minimum - 55.0) < 1e-9);
    QTest::mouseClick(panDown, Qt::RightButton);
    QVERIFY(std::abs(plot->valueRange(0).minimum - 50.0) < 1e-9);
    QTest::mouseClick(zoomInY, Qt::RightButton);
    const double fineYWidth = plot->valueRange(0).maximum -
                              plot->valueRange(0).minimum;
    QVERIFY(fineYWidth > 93.2 && fineYWidth < 93.4);
    QTest::mouseClick(zoomInY, Qt::LeftButton);
    const double coarseYWidth = plot->valueRange(0).maximum -
                                plot->valueRange(0).minimum;
    QVERIFY(coarseYWidth > 46.6 && coarseYWidth < 46.7);
    QTest::mouseClick(zoomOutY, Qt::RightButton);
    QVERIFY(std::abs(plot->valueRange(0).maximum -
                     plot->valueRange(0).minimum -
                     coarseYWidth * 1.071773462536293) < 1e-9);
    plot->setCurveSamples(0, {{base, 50.0, 0, 0}});
    QVERIFY(std::abs(plot->valueRange(0).maximum -
                     plot->valueRange(0).minimum -
                     coarseYWidth * 1.071773462536293) < 1e-9);
    window.findChild<QAction*>(QStringLiteral("resetAction"))->trigger();
    QCOMPARE(plot->valueRange(0).minimum, 0.0);
    QCOMPARE(plot->valueRange(0).maximum, 100.0);
    QCOMPARE(plot->valueRange(1).minimum, 0.0);
    QCOMPARE(plot->valueRange(1).maximum, 3.0);
    plot->setVisibleTimeRange({base - std::chrono::seconds(1),
                               base + std::chrono::seconds(1)});
    plot->autoScale();
    QVERIFY(plot->valueRange(0).maximum < 60.0);
    window.findChild<QAction*>(QStringLiteral("resetAction"))->trigger();
    QCOMPARE(plot->valueRange(0).minimum, 0.0);
    QCOMPARE(plot->valueRange(0).maximum, 100.0);
  }
  void graphToolbarTooltipsOmitMenuMnemonics() {
    // Tooltips are plain text, so a menu mnemonic would show literally
    // ("Pan &Left"); every toolbar button uses its action's stripped tooltip.
    striptool::MainWindow window;
    window.show();
    auto* toolbar = window.findChild<QWidget*>(QStringLiteral("graphToolbar"));
    QVERIFY(toolbar);
    int actionButtons = 0;
    for (auto* button : toolbar->findChildren<QToolButton*>()) {
      QVERIFY2(!button->toolTip().contains(QLatin1Char('&')),
               qPrintable(button->objectName() + QStringLiteral(": ") + button->toolTip()));
      if (!button->defaultAction()) continue;
      ++actionButtons;
      QCOMPARE(button->toolTip(), button->defaultAction()->toolTip());
    }
    QCOMPARE(actionButtons, 12);
    QCOMPARE(window.findChild<QToolButton*>(QStringLiteral("panLeftButton"))->toolTip(),
             QStringLiteral("Pan Left"));
    QCOMPARE(window.findChild<QToolButton*>(QStringLiteral("zoomInYButton"))->toolTip(),
             QStringLiteral("Zoom In Y"));
  }
  void plotWidgetRetainsHistoryAcrossLiveRefreshAndModelEdits() {
    auto model = striptool::makeDefaultModel();
    model.curves[0].name = "history:test";
    model.curves[0].nameSet = true;
    striptool::PlotWidget plot;
    plot.setModel(model);
    const auto base = std::chrono::system_clock::from_time_t(1000);
    plot.setCurveSamples(0, {{base + std::chrono::seconds(10), 10.0, 0, 0}});
    plot.joinHistoricalSamples(0, {{base, 1.0, 0, 0}});
    plot.setVisibleTimeRange({base, base + std::chrono::seconds(20)});
    const auto range = plot.visibleTimeRange();
    model.graph.lineWidth = 3;
    plot.setModel(model);
    QCOMPARE(plot.visibleTimeRange().start, range.start);
    QVERIFY(!plot.autoScroll());
    plot.setCurveSamples(0, {{base + std::chrono::seconds(20), 20.0, 0, 0}});
    QCOMPARE(plot.curveSamples(0).size(), std::size_t{2});
    QCOMPARE(plot.curveSamples(0).front().value, 1.0);
    plot.clearCurveSamples(0);
    QVERIFY(plot.curveSamples(0).empty());
  }
  void autoScaleTracksVisibleTrace() {
    auto model = striptool::makeDefaultModel();
    model.curves[0].name = "scale:test";
    model.curves[0].nameSet = true;
    model.curves[0].minimumSet = true;
    model.curves[0].maximumSet = true;
    striptool::PlotWidget plot;
    plot.setModel(model);
    const auto base = std::chrono::system_clock::from_time_t(1000);
    plot.setCurveSamples(0, {{base, 5.0, 0, 0},
                             {base + std::chrono::seconds(10), 1000.0, 0, 0}});
    plot.setVisibleTimeRange({base, base + std::chrono::seconds(5)});
    plot.autoScale();
    QCOMPARE(plot.valueRange(0).minimum, 4.75);
    QCOMPARE(plot.valueRange(0).maximum, 5.25);
    plot.setCurveSamples(0, {{base, 5.0, 0, 0},
                             {base + std::chrono::seconds(10), 2000.0, 0, 0}});
    QCOMPARE(plot.valueRange(0).maximum, 5.25);
  }
  void automaticMetadataDoesNotCancelRequestedAutoScale() {
    auto model = striptool::makeDefaultModel();
    model.curves[0].name = "scale:metadata";
    model.curves[0].nameSet = true;
    model.curves[0].minimum = 0.0;
    model.curves[0].minimumSet = true;
    striptool::PlotWidget plot;
    plot.setModel(model);
    const auto base = std::chrono::system_clock::from_time_t(1000);
    plot.setCurveSamples(0, {{base, 5.0, 0, 0},
                             {base + std::chrono::seconds(10), 10.0, 0, 0}});
    plot.setVisibleTimeRange({base, base + std::chrono::seconds(10)});
    plot.autoScale();
    QVERIFY(plot.valueRange(0).minimum > 0.0);
    model.curves[0].maximum = 100.0;
    plot.setModel(model);
    QVERIFY(plot.valueRange(0).minimum > 0.0);
    QVERIFY(plot.valueRange(0).maximum < 100.0);
  }
  void globalAutoScaleIgnoresIndividualConfiguredBounds() {
    auto model = striptool::makeDefaultModel();
    model.curves[0].name = "visible:test";
    model.curves[0].nameSet = true;
    striptool::PlotWidget plot;
    plot.setModel(model);
    const auto base = std::chrono::system_clock::from_time_t(1000);
    plot.setCurveSamples(0, {{base, 5.0, 0, 0},
                             {base + std::chrono::seconds(10), 1000.0, 0, 0}});
    plot.setVisibleTimeRange({base, base + std::chrono::seconds(5)});
    QCOMPARE(plot.valueRange(0).maximum, 5.25);
    model.curves[0].minimum = 4.0;
    model.curves[0].maximum = 6.0;
    model.curves[0].minimumSet = true;
    model.curves[0].maximumSet = true;
    plot.setModel(model);
    QCOMPARE(plot.valueRange(0).minimum, 4.75);
    QCOMPARE(plot.valueRange(0).maximum, 5.25);
    plot.resetVerticalView();
    QCOMPARE(plot.valueRange(0).minimum, 4.0);
    QCOMPARE(plot.valueRange(0).maximum, 6.0);
  }
  void liveScrollAdvancesWhenSamplesStop() {
    auto model = striptool::makeDefaultModel();
    model.timing.timespanSeconds = 10;
    model.curves[0].name = "stopped:test";
    model.curves[0].nameSet = true;
    striptool::PlotWidget plot;
    plot.setModel(model);
    const auto old = std::chrono::system_clock::now() - std::chrono::seconds(30);
    plot.setCurveSamples(0, {{old, 1.0, 0, 0}});
    QVERIFY(plot.visibleTimeRange().end > old + std::chrono::seconds(20));
    const auto beforeRefresh = plot.visibleTimeRange().end;
    QTest::qWait(20);
    plot.advanceToNow();
    QVERIFY(plot.visibleTimeRange().end > beforeRefresh);
    const auto liveRange = plot.visibleTimeRange();
    plot.setPaused(true);
    plot.advanceToNow();
    QCOMPARE(plot.visibleTimeRange().end, liveRange.end);
  }
  void liveRefreshDoesNotRewindTheTimeWindow() {
    auto model = striptool::makeDefaultModel();
    model.curves[0].name = "delayed:test";
    model.curves[0].nameSet = true;
    striptool::PlotWidget plot;
    plot.setModel(model);
    const auto old = std::chrono::system_clock::now() - std::chrono::seconds(30);
    plot.setCurveSamples(0, {{old, 1.0, 0, 0}});
    plot.advanceToNow();
    const auto liveEnd = plot.visibleTimeRange().end;
    plot.setCurveSamples(0, {{old, 1.0, 0, 0}});
    QCOMPARE(plot.visibleTimeRange().end, liveEnd);
    const auto future = liveEnd + std::chrono::seconds(10);
    plot.setCurveSamples(0, {{old, 1.0, 0, 0}, {future, 2.0, 0, 0}});
    QVERIFY(plot.visibleTimeRange().end >= liveEnd);
    QVERIFY(plot.visibleTimeRange().end < future);
    plot.advanceToNow();
    QVERIFY(plot.visibleTimeRange().end < future);
  }
  void appendedSampleUpdatesLiveAutomaticRangeImmediately() {
    auto model = striptool::makeDefaultModel();
    model.curves[0].name = "append:test";
    model.curves[0].nameSet = true;
    striptool::PlotWidget plot;
    plot.setModel(model);
    const auto now = std::chrono::system_clock::now();
    plot.setCurveSamples(0, {{now, 1.0, 0, 0}});
    const auto future = plot.visibleTimeRange().end + std::chrono::seconds(10);
    plot.appendSample(0, {future, 100.0, 0, 0});
    QVERIFY(plot.visibleTimeRange().end < future);
    QVERIFY(plot.valueRange(0).maximum < 100.0);
  }
  void panDraggedBackToStartRestoresOriginalRange() {
    auto model = striptool::makeDefaultModel();
    model.curves[0].name = "pan:test";
    model.curves[0].nameSet = true;
    striptool::PlotWidget plot;
    plot.resize(800, 500);
    plot.setModel(model);
    const auto base = std::chrono::system_clock::from_time_t(1000);
    plot.setVisibleTimeRange({base, base + std::chrono::seconds(100)});
    plot.show();
    const auto original = plot.visibleTimeRange();
    const QPoint start(400, 300);
    QTest::mousePress(&plot, Qt::LeftButton, Qt::NoModifier, start);
    moveWhileDragging(&plot, start + QPoint(60, 0), Qt::LeftButton);
    QVERIFY(plot.visibleTimeRange().start < original.start);
    moveWhileDragging(&plot, start, Qt::LeftButton);
    QCOMPARE(plot.visibleTimeRange().start, original.start);
    QCOMPARE(plot.visibleTimeRange().end, original.end);
    QTest::mouseRelease(&plot, Qt::LeftButton, Qt::NoModifier, start);
    QCOMPARE(plot.visibleTimeRange().start, original.start);
    QCOMPARE(plot.visibleTimeRange().end, original.end);
  }
  void stationaryPanKeepsAutoScroll() {
    auto model = striptool::makeDefaultModel();
    model.curves[0].name = "pan:test";
    model.curves[0].nameSet = true;
    striptool::PlotWidget plot;
    plot.resize(800, 500);
    plot.setModel(model);
    plot.show();
    const QPoint panPoint(500, 300);
    QTest::mousePress(&plot, Qt::LeftButton, Qt::NoModifier, panPoint);
    moveWhileDragging(&plot, panPoint, Qt::LeftButton);
    QVERIFY(plot.autoScroll());
    QTest::mouseRelease(&plot, Qt::LeftButton, Qt::NoModifier, panPoint);
  }
  void livePanDragUsesStableRangeAndStationaryReleaseCatchesUp() {
    auto model = striptool::makeDefaultModel();
    model.curves[0].name = "pan:test";
    model.curves[0].nameSet = true;
    striptool::PlotWidget plot;
    plot.resize(800, 500);
    plot.setModel(model);
    plot.show();
    const auto now = std::chrono::system_clock::now();
    plot.setCurveSamples(0, {{now, 1.0, 0, 0}});
    const QPoint start(400, 300);
    const auto original = plot.visibleTimeRange();
    QTest::mousePress(&plot, Qt::LeftButton, Qt::NoModifier, start);
    const auto future = original.end + std::chrono::seconds(20);
    plot.setCurveSamples(0, {{now, 1.0, 0, 0}, {future, 2.0, 0, 0}});
    plot.advanceToNow();
    QCOMPARE(plot.visibleTimeRange().end, original.end);
    moveWhileDragging(&plot, start + QPoint(40, 0), Qt::LeftButton);
    QVERIFY(plot.visibleTimeRange().start < original.start);
    QVERIFY(!plot.autoScroll());
    QTest::mouseRelease(&plot, Qt::LeftButton, Qt::NoModifier,
                        start + QPoint(40, 0));
    QVERIFY(plot.visibleTimeRange().end < future);

    plot.resetView();
    const auto beforeClick = plot.visibleTimeRange();
    QTest::mousePress(&plot, Qt::LeftButton, Qt::NoModifier, start);
    const auto later = future + std::chrono::seconds(20);
    plot.appendSample(0, {later, 3.0, 0, 0});
    QCOMPARE(plot.visibleTimeRange().end, beforeClick.end);
    QTest::mouseRelease(&plot, Qt::LeftButton, Qt::NoModifier, start);
    QVERIFY(plot.visibleTimeRange().end > beforeClick.end);
    QVERIFY(plot.visibleTimeRange().end < later);
    QVERIFY(plot.autoScroll());
  }
  void stationaryClicksKeepLiveZoomDuration() {
    auto model = striptool::makeDefaultModel();
    model.curves[0].name = "zoom:test";
    model.curves[0].nameSet = true;
    striptool::PlotWidget plot;
    plot.resize(800, 500);
    plot.setModel(model);
    plot.show();
    plot.setCurveSamples(0, {{std::chrono::system_clock::now(), 1.0, 0, 0}});
    const auto seconds = [&plot] {
      const auto visible = plot.visibleTimeRange();
      return std::chrono::duration<double>(visible.end - visible.start).count();
    };
    const QPoint start(400, 300);
    // A release that did not pan catches the live view up to now but keeps
    // its toolbar zoom duration; only Reset View restores the History length.
    for (const double factor : {0.5, 2.0}) {
      plot.resetView();
      plot.zoom(factor);
      QVERIFY(plot.autoScroll());
      const double zoomed = seconds();
      QVERIFY(std::abs(zoomed - 300.0 * factor) < 1e-3);
      const auto beforeClick = plot.visibleTimeRange();
      QTest::mouseClick(&plot, Qt::LeftButton, Qt::NoModifier, start);
      QCOMPARE(seconds(), zoomed);
      QVERIFY(plot.visibleTimeRange().end >= beforeClick.end);
      QVERIFY(plot.autoScroll());
      QTest::mousePress(&plot, Qt::LeftButton, Qt::NoModifier, start);
      moveWhileDragging(&plot, start + QPoint(0, 20), Qt::LeftButton);
      QTest::mouseRelease(&plot, Qt::LeftButton, Qt::NoModifier, start + QPoint(0, 20));
      QCOMPARE(seconds(), zoomed);
      QVERIFY(plot.autoScroll());
    }
    plot.resetView();
    plot.zoom(0.25);
    const double zoomed = seconds();
    QVERIFY(plot.addAnnotationAt(start, QStringLiteral("hold me")) >= 0);
    QTest::mousePress(&plot, Qt::MiddleButton, Qt::NoModifier, start + QPoint(4, 4));
    QTest::mouseRelease(&plot, Qt::MiddleButton, Qt::NoModifier, start + QPoint(4, 4));
    QCOMPARE(plot.selectedAnnotation(), 0);
    QCOMPARE(seconds(), zoomed);
    QVERIFY(plot.autoScroll());
    const auto annotationTime = plot.model().annotations[0].time;
    QTest::mousePress(&plot, Qt::MiddleButton, Qt::NoModifier, start + QPoint(4, 4));
    moveWhileDragging(&plot, start + QPoint(44, 4), Qt::MiddleButton);
    QTest::mouseRelease(&plot, Qt::MiddleButton, Qt::NoModifier, start + QPoint(44, 4));
    QVERIFY(plot.model().annotations[0].time > annotationTime);
    QCOMPARE(seconds(), zoomed);
    QVERIFY(plot.autoScroll());
  }
  void doubleClickAnnotatesClickedTimeInLiveZoom() {
    auto model = striptool::makeDefaultModel();
    model.curves[0].name = "note:test";
    model.curves[0].nameSet = true;
    striptool::PlotWidget plot;
    plot.resize(800, 500);
    plot.setModel(model);
    plot.show();
    plot.setCurveSamples(0, {{std::chrono::system_clock::now(), 1.0, 0, 0}});
    plot.zoom(0.5);
    const auto zoomed = plot.visibleTimeRange();
    const QPoint point(300, 300);
    // The time under the pointer before the double-click starts.
    const int reference = plot.addAnnotationAt(point, QStringLiteral("reference"));
    QVERIFY(reference >= 0);
    const auto clicked = plot.model().annotations[static_cast<std::size_t>(reference)].time;
    QVERIFY(plot.removeAnnotation(reference));
    // Qt delivers a press and release before the double-click, which then
    // asks for the annotation text.
    QTest::mousePress(&plot, Qt::LeftButton, Qt::NoModifier, point);
    QTest::mouseRelease(&plot, Qt::LeftButton, Qt::NoModifier, point);
    bool answered = false;
    QTimer::singleShot(0, &plot, [&answered] {
      auto* dialog = qobject_cast<QInputDialog*>(QApplication::activeModalWidget());
      if (!dialog) return;
      dialog->setTextValue(QStringLiteral("clicked here"));
      dialog->accept();
      answered = true;
    });
    QTest::mouseDClick(&plot, Qt::LeftButton, Qt::NoModifier, point);
    QTest::mouseRelease(&plot, Qt::LeftButton, Qt::NoModifier, point);
    QVERIFY(answered);
    QCOMPARE(plot.model().annotations.size(), std::size_t(1));
    const auto& note = plot.model().annotations[0];
    QCOMPARE(QString::fromStdString(note.text), QStringLiteral("clicked here"));
    const double error = std::chrono::duration<double>(note.time - clicked).count();
    QVERIFY2(std::abs(error) < 1.0,
             qPrintable(QStringLiteral("annotation %1 s from the clicked time").arg(error)));
    const auto visible = plot.visibleTimeRange();
    QCOMPARE(visible.end - visible.start, zoomed.end - zoomed.start);
    QVERIFY(plot.autoScroll());
  }
  void dragReleaseAppliesItsFinalPosition() {
    auto model = striptool::makeDefaultModel();
    model.curves[0].name = "drag:test";
    model.curves[0].nameSet = true;
    model.curves[0].minimum = 0.0;
    model.curves[0].maximum = 10.0;
    model.curves[0].minimumSet = true;
    model.curves[0].maximumSet = true;
    striptool::PlotWidget plot;
    plot.resize(800, 500);
    plot.setModel(model);
    const auto base = std::chrono::system_clock::from_time_t(1000);
    plot.setVisibleTimeRange({base, base + std::chrono::seconds(100)});
    plot.show();

    QTest::mousePress(&plot, Qt::LeftButton, Qt::NoModifier, QPoint(300, 300));
    QTest::mouseRelease(&plot, Qt::LeftButton, Qt::NoModifier, QPoint(350, 300));
    QVERIFY(plot.visibleTimeRange().start < base - std::chrono::seconds(8));
    QVERIFY(!plot.autoScroll());

    const QPoint anchor(400, 200);
    QVERIFY(plot.addAnnotationAt(anchor, QStringLiteral("note")) >= 0);
    const auto originalTime = plot.model().annotations[0].time;
    const double originalValue = *plot.model().annotations[0].value;
    QTest::mousePress(&plot, Qt::MiddleButton, Qt::NoModifier,
                      anchor + QPoint(4, 4));
    QTest::mouseRelease(&plot, Qt::MiddleButton, Qt::NoModifier,
                        anchor + QPoint(44, 24));
    QVERIFY(plot.model().annotations[0].time > originalTime);
    QVERIFY(*plot.model().annotations[0].value < originalValue);
  }
  void lostMouseReleaseCannotContinueDragging() {
    auto model = striptool::makeDefaultModel();
    model.curves[0].name = "drag:test";
    model.curves[0].nameSet = true;
    striptool::PlotWidget plot;
    plot.resize(800, 500);
    plot.setModel(model);
    plot.show();
    const QPoint start(400, 230);
    QVERIFY(plot.addAnnotationAt(start, QStringLiteral("note")) >= 0);
    const auto annotationTime = plot.model().annotations[0].time;
    QTest::mousePress(&plot, Qt::MiddleButton, Qt::NoModifier, start + QPoint(4, 4));
    moveWhileDragging(&plot, start + QPoint(44, 4), Qt::NoButton);
    QCOMPARE(plot.model().annotations[0].time, annotationTime);
    moveWhileDragging(&plot, start + QPoint(64, 4), Qt::NoButton);
    QCOMPARE(plot.model().annotations[0].time, annotationTime);

    const auto range = plot.visibleTimeRange();
    QTest::mousePress(&plot, Qt::LeftButton, Qt::NoModifier, QPoint(500, 350));
    moveWhileDragging(&plot, QPoint(540, 350), Qt::NoButton);
    QVERIFY(std::abs(std::chrono::duration<double>(
        plot.visibleTimeRange().start - range.start).count()) < 1.0);
    QVERIFY(plot.autoScroll());
  }
  void lightAnnotationTextRemainsReadable() {
    auto model = striptool::makeDefaultModel();
    model.curves[0].name = "light:test";
    model.curves[0].nameSet = true;
    model.curves[0].minimum = 0;
    model.curves[0].maximum = 100;
    model.curves[0].minimumSet = true;
    model.curves[0].maximumSet = true;
    model.colors.curves[0] = {65535, 65535, 0, 65535};
    model.graph.xGrid = striptool::GridMode::None;
    model.graph.yGrid = striptool::GridMode::None;
    striptool::PlotWidget plot;
    plot.resize(800, 500);
    plot.setModel(model);
    plot.show();
    QVERIFY(plot.addAnnotationAt(QPoint(300, 190), QStringLiteral("Note")) >= 0);
    plot.selectAnnotation(-1);
    QImage image(plot.size(), QImage::Format_ARGB32_Premultiplied);
    plot.render(&image);
    int darkTextPixels = 0;
    for (int y = 194; y < 215; ++y)
      for (int x = 306; x < 345; ++x) {
        const QColor pixel = image.pixelColor(x, y);
        if (pixel.red() < 120 && pixel.green() < 120 && pixel.blue() < 120)
          ++darkTextPixels;
      }
    QVERIFY(darkTextPixels > 5);
  }
  void plotWidgetRendersFixtureOffscreen() {
    auto model = striptool::makeDefaultModel();
    QVERIFY(striptool::readConfigurationFile(fixture("visual-baseline-1.2.stp"), model).success);
    striptool::PlotWidget plot;
    plot.resize(800, 500);
    plot.setModel(model);
    const auto end = std::chrono::system_clock::now();
    std::vector<striptool::Sample> samples;
    for (int i = 0; i <= 300; ++i)
      samples.push_back({end - std::chrono::seconds(300 - i),
                         50.0 + 35.0 * std::sin(i / 20.0), 0, 0});
    plot.setCurveSamples(0, std::move(samples));
    plot.setVisibleTimeRange({end - std::chrono::seconds(300), end});
    QImage image(plot.size(), QImage::Format_ARGB32_Premultiplied);
    image.fill(Qt::transparent);
    plot.render(&image);
    QVERIFY(!image.isNull());
    int nonBackground = 0;
    const QColor background = image.pixelColor(5, 5);
    for (int y = 0; y < image.height(); y += 5)
      for (int x = 0; x < image.width(); x += 5)
        if (image.pixelColor(x, y) != background) ++nonBackground;
    QVERIFY(nonBackground > 100);
    const auto tracePixels = [](const QImage& frame) {
      int count = 0;
      for (int y = 70; y < 430; ++y)
        for (int x = 100; x < 700; ++x) {
          const QColor pixel = frame.pixelColor(x, y);
          if (pixel.blue() > 150 && pixel.red() < 100 && pixel.green() < 100)
            ++count;
        }
      return count;
    };
    QVERIFY(tracePixels(image) > 100);
    const QString output = qEnvironmentVariable("QTSTRIPTOOL_VISUAL_OUTPUT");
    if (!output.isEmpty()) {
      QVERIFY(image.save(output));
      QVERIFY(plot.addAnnotationAt(QPoint(300, 190), QStringLiteral("Operator note")) >= 0);
      plot.render(&image);
      QVERIFY(tracePixels(image) > 100);
      const auto directory = std::filesystem::path(output.toStdString()).parent_path();
      QVERIFY(image.save(QString::fromStdString((directory / "annotation.png").string())));
      auto manyCurves = striptool::makeDefaultModel();
      manyCurves.timing.timespanSeconds = 300;
      for (std::size_t curve = 0; curve < striptool::kMaximumCurves; ++curve) {
        auto& config = manyCurves.curves[curve];
        config.name = "test:curve:" + std::to_string(curve + 1);
        config.nameSet = true;
        config.units = "percent";
        config.minimum = 0.0;
        config.maximum = 100.0;
        config.minimumSet = true;
        config.maximumSet = true;
      }
      striptool::PlotWidget tenCurvePlot;
      tenCurvePlot.resize(1200, 650);
      tenCurvePlot.setModel(manyCurves);
      for (std::size_t curve = 0; curve < striptool::kMaximumCurves; ++curve) {
        std::vector<striptool::Sample> curveSamples;
        for (int i = 0; i <= 300; i += 10)
          curveSamples.push_back({end - std::chrono::seconds(300 - i),
                                  50.0 + 35.0 * std::sin(i / 20.0 + curve), 0, 0});
        tenCurvePlot.setCurveSamples(curve, std::move(curveSamples));
      }
      tenCurvePlot.setVisibleTimeRange({end - std::chrono::seconds(300), end});
      QImage tenCurveImage(tenCurvePlot.size(), QImage::Format_ARGB32_Premultiplied);
      tenCurveImage.fill(Qt::transparent);
      tenCurvePlot.render(&tenCurveImage);
      QVERIFY(tenCurveImage.save(QString::fromStdString((directory / "ten-curves.png").string())));
    }
  }
  void mainAndControlsRenderOffscreen() {
    auto model = striptool::makeDefaultModel();
    model.curves[0].name = "CPU_Usage";
    model.curves[0].nameSet = true;
    model.curves[0].units = "percent";
    model.curves[0].minimum = 0.0;
    model.curves[0].maximum = 100.0;
    model.curves[0].minimumSet = true;
    model.curves[0].maximumSet = true;
    striptool::MainWindow window(model);
    window.resize(900, 620);
    const auto end = std::chrono::system_clock::now();
    window.plotWidget()->setCurveSamples(0,
        {{end - std::chrono::seconds(120), 40.0, 0, 0},
         {end - std::chrono::seconds(60), 70.0, 0, 0},
         {end, 50.0, 0, 0}});
    window.show();
    window.showControls();
    striptool::ChannelMetadata metadata;
    metadata.connection = striptool::ConnectionState::Connected;
    window.controlsWindow()->setChannelMetadata(0, metadata);
    QApplication::processEvents();
    const QString output = qEnvironmentVariable("QTSTRIPTOOL_VISUAL_OUTPUT");
    if (!output.isEmpty()) {
      const auto directory = std::filesystem::path(output.toStdString()).parent_path();
      QVERIFY(window.grab().save(QString::fromStdString((directory / "main-window.png").string())));
      QVERIFY(window.controlsWindow()->grab().save(
          QString::fromStdString((directory / "controls-window.png").string())));
    }
  }
  void performanceTenCurveBufferAndLargeRender() {
    auto model = striptool::makeDefaultModel();
    model.timing.numberOfSamples = 10000;
    model.timing.timespanSeconds = 10000;
    for (std::size_t curve = 0; curve < striptool::kMaximumCurves; ++curve) {
      model.curves[curve].name = "performance:" + std::to_string(curve);
      model.curves[curve].nameSet = true;
      model.curves[curve].minimum = -1.0;
      model.curves[curve].maximum = 1.0;
      model.curves[curve].minimumSet = true;
      model.curves[curve].maximumSet = true;
    }
    striptool::PlotWidget plot;
    plot.resize(1200, 700);
    plot.setModel(model);
    const auto start = std::chrono::system_clock::now();
    QElapsedTimer timer;
    timer.start();
    for (std::size_t curve = 0; curve < striptool::kMaximumCurves; ++curve) {
      std::vector<striptool::Sample> samples;
      samples.reserve(10000);
      for (int i = 0; i < 10000; ++i)
        samples.push_back({start + std::chrono::seconds(i),
                           std::sin(i * 0.01 + curve), 0, 0});
      plot.setCurveSamples(curve, std::move(samples));
      QCOMPARE(plot.curveSamples(curve).size(), std::size_t{10000});
    }
    QImage image(plot.size(), QImage::Format_ARGB32_Premultiplied);
    image.fill(Qt::transparent);
    plot.render(&image);
    QVERIFY2(timer.elapsed() < 10000,
             "Ten-curve buffering and large-range render exceeded 10 seconds");
  }
  void performanceWindowStartupAndShutdown() {
    QElapsedTimer timer;
    timer.start();
    for (int i = 0; i < 25; ++i) {
      striptool::MainWindow window;
      window.show();
      QApplication::processEvents();
    }
    QVERIFY2(timer.elapsed() < 10000,
             "Twenty-five window startup/shutdown cycles exceeded 10 seconds");
  }
};
int main(int argc, char** argv) {
  // No test uses a site PV: search only this host, before any CA context
  // exists. Unless the caller chose an archive, use an unused loopback port.
  qputenv("EPICS_CA_AUTO_ADDR_LIST", "NO");
  qputenv("EPICS_CA_ADDR_LIST", "127.0.0.1");
  qunsetenv("EPICS_CA_NAME_SERVERS");
  qputenv("EPICS_PVA_AUTO_ADDR_LIST", "NO");
  qputenv("EPICS_PVA_ADDR_LIST", "127.0.0.1");
  qunsetenv("EPICS_PVA_NAME_SERVERS");
  if (qgetenv("QTSTRIPTOOL_ARCHIVER_URL").trimmed().isEmpty())
    qputenv("QTSTRIPTOOL_ARCHIVER_URL", "http://127.0.0.1:9/retrieval");
  striptool::setDefaultApplicationStyle();
  QApplication application(argc, argv);
  striptool::configureApplication(application);
  // Every test, including an individually selected test, must leave the
  // operator's recent files and preferences alone.
  QTemporaryDir settingsDirectory;
  if (!settingsDirectory.isValid()) return 1;
  QSettings::setDefaultFormat(QSettings::IniFormat);
  QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, settingsDirectory.path());
  QSettings::setPath(QSettings::IniFormat, QSettings::SystemScope, settingsDirectory.path());
  SmokeTests tests;
  return QTest::qExec(&tests, argc, argv);
}
#include "test_smoke.moc"
