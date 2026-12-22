/*
*  This file is part of openauto project.
*  Copyright (C) 2018 f1x.studio (Michal Szwaj)
*
*  openauto is free software: you can redistribute it and/or modify
*  it under the terms of the GNU General Public License as published by
*  the Free Software Foundation; either version 3 of the License, or
*  (at your option) any later version.

*  openauto is distributed in the hope that it will be useful,
*  but WITHOUT ANY WARRANTY; without even the implied warranty of
*  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
*  GNU General Public License for more details.
*
*  You should have received a copy of the GNU General Public License
*  along with openauto. If not, see <http://www.gnu.org/licenses/>.
*/

#include <thread>
#include <cstdlib>
#include <QApplication>
#include <QCheckBox>
#include <QComboBox>
#include <QDialog>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QSettings>
#include <QScreen>
#include <QWindow>
#include <QDesktopWidget>
#include <aasdk/USB/USBHub.hpp>
#include <aasdk/USB/ConnectedAccessoriesEnumerator.hpp>
#include <aasdk/USB/AccessoryModeQueryChain.hpp>
#include <aasdk/USB/AccessoryModeQueryChainFactory.hpp>
#include <aasdk/USB/AccessoryModeQueryFactory.hpp>
#include <aasdk/TCP/TCPWrapper.hpp>
#include <boost/log/utility/setup.hpp>
#include <f1x/openauto/autoapp/App.hpp>
#include <f1x/openauto/autoapp/Configuration/IConfiguration.hpp>
#include <f1x/openauto/autoapp/Configuration/RecentAddressesList.hpp>
#include <f1x/openauto/autoapp/Service/AndroidAutoEntityFactory.hpp>
#include <f1x/openauto/autoapp/Service/ServiceFactory.hpp>
#include <f1x/openauto/autoapp/Configuration/Configuration.hpp>
#include <f1x/openauto/autoapp/UI/MainWindow.hpp>
#include <f1x/openauto/autoapp/UI/SettingsWindow.hpp>
#include <f1x/openauto/autoapp/UI/ConnectDialog.hpp>
#include <f1x/openauto/autoapp/UI/WarningDialog.hpp>
#include <f1x/openauto/autoapp/UI/UpdateDialog.hpp>
#include <f1x/openauto/Common/Log.hpp>

namespace autoapp = f1x::openauto::autoapp;
using ThreadPool = std::vector<std::thread>;

void startUSBWorkers(boost::asio::io_service& ioService, libusb_context* usbContext, ThreadPool& threadPool)
{
    auto usbWorker = [&ioService, usbContext]() {
        timeval libusbEventTimeout{1, 0};

        while(!ioService.stopped())
        {
            libusb_handle_events_timeout_completed(usbContext, &libusbEventTimeout, nullptr);
        }
    };

    threadPool.emplace_back(usbWorker);
    threadPool.emplace_back(usbWorker);
    threadPool.emplace_back(usbWorker);
    threadPool.emplace_back(usbWorker);
}

void startIOServiceWorkers(boost::asio::io_service& ioService, ThreadPool& threadPool)
{
    auto ioServiceWorker = [&ioService]() {
        ioService.run();
    };

    threadPool.emplace_back(ioServiceWorker);
    threadPool.emplace_back(ioServiceWorker);
    threadPool.emplace_back(ioServiceWorker);
    threadPool.emplace_back(ioServiceWorker);
}

void configureLogging() {
    const std::string logIni = "openauto-logs.ini";
    std::ifstream logSettings(logIni);
    if (logSettings.good()) {
        try {
            // For boost < 1.71 the severity types are not automatically parsed so lets register them.
            boost::log::register_simple_filter_factory<boost::log::trivial::severity_level>("Severity");
            boost::log::register_simple_formatter_factory<boost::log::trivial::severity_level, char>("Severity");
            boost::log::init_from_stream(logSettings);
        } catch (std::exception const & e) {
            OPENAUTO_LOG(warning) << "[OpenAuto] " << logIni << " was provided but was not valid.";
        }
    }
}

int main(int argc, char* argv[])
{
    configureLogging();

    libusb_context* usbContext;
    if(libusb_init(&usbContext) != 0)
    {
        OPENAUTO_LOG(error) << "[AutoApp] libusb_init failed.";
        return 1;
    }

    boost::asio::io_service ioService;
    boost::asio::io_service::work work(ioService);
    std::vector<std::thread> threadPool;
    startUSBWorkers(ioService, usbContext, threadPool);
    startIOServiceWorkers(ioService, threadPool);

    QApplication qApplication(argc, argv);
    qApplication.setOrganizationName("OpenAuto");
    qApplication.setApplicationName("Android Auto");

    auto configuration = std::make_shared<autoapp::configuration::Configuration>();
    QSettings startupSettings(QSettings::IniFormat, QSettings::UserScope, "OpenAuto", "Startup");

    const auto screens = qApplication.screens();
    for (QScreen *screen : screens) {
      OPENAUTO_LOG(info) << "[AutoApp] Screen name: " << screen->name().toStdString();
      OPENAUTO_LOG(info) << "[AutoApp] Screen geometry: " << screen->geometry().width()
                         << "x" << screen->geometry().height();
    }

    const char *requestedScreenName = std::getenv("OPENAUTO_DISPLAY");
    QString preferredDisplay = startupSettings.value("DisplayName").toString();
    if (preferredDisplay.isEmpty() && requestedScreenName != nullptr) {
      preferredDisplay = QString::fromLocal8Bit(requestedScreenName);
    }

    QScreen *initialScreen = QGuiApplication::primaryScreen();
    for (QScreen *screen : screens) {
      if (screen->name() == preferredDisplay) {
        initialScreen = screen;
        break;
      }
    }

    QDialog startupDialog;
    startupDialog.setWindowTitle("Android Auto startup settings");
    startupDialog.setWindowFlag(Qt::WindowStaysOnTopHint);
    auto *startupForm = new QFormLayout(&startupDialog);
    auto *displayCombo = new QComboBox(&startupDialog);
    auto *resolutionCombo = new QComboBox(&startupDialog);
    auto *rememberChoices = new QCheckBox("Remember these choices for next time", &startupDialog);
    auto *startupButtons = new QDialogButtonBox(
        QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &startupDialog);

    for (int i = 0; i < screens.size(); ++i) {
      QScreen *screen = screens.at(i);
      const QRect geometry = screen->geometry();
      displayCombo->addItem(
          QString("%1 (%2 x %3)").arg(screen->name()).arg(geometry.width()).arg(geometry.height()), i);
      if (screen == initialScreen) {
        displayCombo->setCurrentIndex(i);
      }
    }
    if (screens.isEmpty()) {
      displayCombo->addItem("Default display", -1);
    }

    using ResolutionType =
        aap_protobuf::service::media::sink::message::VideoCodecResolutionType;
    resolutionCombo->addItem("800 x 480", static_cast<int>(ResolutionType::VIDEO_800x480));
    resolutionCombo->addItem("1280 x 720", static_cast<int>(ResolutionType::VIDEO_1280x720));
    resolutionCombo->addItem("1920 x 1080", static_cast<int>(ResolutionType::VIDEO_1920x1080));

    int preferredResolution = static_cast<int>(configuration->getVideoResolution());
    if (startupSettings.contains("Resolution")) {
      preferredResolution = startupSettings.value("Resolution").toInt();
    }
    const int resolutionIndex = resolutionCombo->findData(preferredResolution);
    if (resolutionIndex >= 0) {
      resolutionCombo->setCurrentIndex(resolutionIndex);
    }

    const bool hasRememberedChoices =
        startupSettings.contains("DisplayName") || startupSettings.contains("Resolution");
    rememberChoices->setChecked(!hasRememberedChoices ||
                                startupSettings.value("RememberChoices", true).toBool());

    startupForm->addRow("Display:", displayCombo);
    startupForm->addRow("Android Auto resolution:", resolutionCombo);
    startupForm->addRow(QString(), rememberChoices);
    startupForm->addRow(startupButtons);
    QObject::connect(startupButtons, &QDialogButtonBox::accepted,
                     &startupDialog, &QDialog::accept);
    QObject::connect(startupButtons, &QDialogButtonBox::rejected,
                     &startupDialog, &QDialog::reject);

    if (initialScreen != nullptr) {
      startupDialog.winId();
      if (startupDialog.windowHandle() != nullptr) {
        startupDialog.windowHandle()->setScreen(initialScreen);
      }
      const QRect bounds = initialScreen->availableGeometry();
      startupDialog.adjustSize();
      startupDialog.move(bounds.center() - startupDialog.rect().center());
    }

    if (startupDialog.exec() != QDialog::Accepted) {
      ioService.stop();
      std::for_each(threadPool.begin(), threadPool.end(),
                    std::bind(&std::thread::join, std::placeholders::_1));
      libusb_exit(usbContext);
      return 0;
    }

    const int selectedScreenIndex = displayCombo->currentData().toInt();
    QScreen *selectedScreen =
        selectedScreenIndex >= 0 && selectedScreenIndex < screens.size()
            ? screens.at(selectedScreenIndex)
            : QGuiApplication::primaryScreen();
    if (selectedScreen != nullptr) {
      qputenv("OPENAUTO_DISPLAY", selectedScreen->name().toLocal8Bit());
      OPENAUTO_LOG(info) << "[AutoApp] Selected display: "
                         << selectedScreen->name().toStdString();
    } else {
      qunsetenv("OPENAUTO_DISPLAY");
    }

    const auto selectedResolution =
        static_cast<ResolutionType>(resolutionCombo->currentData().toInt());
    configuration->setVideoResolution(selectedResolution);
    OPENAUTO_LOG(info) << "[AutoApp] Selected Android Auto resolution: "
                       << aap_protobuf::service::media::sink::message::VideoCodecResolutionType_Name(
                              selectedResolution);

    if (rememberChoices->isChecked()) {
      startupSettings.setValue("DisplayName",
                               selectedScreen == nullptr ? QString() : selectedScreen->name());
      startupSettings.setValue("Resolution", static_cast<int>(selectedResolution));
      startupSettings.setValue("RememberChoices", true);
    } else {
      startupSettings.remove("DisplayName");
      startupSettings.remove("Resolution");
      startupSettings.remove("RememberChoices");
    }
    startupSettings.sync();

    int width = QApplication::desktop()->width();
    int height = QApplication::desktop()->height();

    QScreen *primaryScreen = QGuiApplication::primaryScreen();
    requestedScreenName = std::getenv("OPENAUTO_DISPLAY");
    if (requestedScreenName != nullptr && requestedScreenName[0] != '\0') {
      for (QScreen *screen : qApplication.screens()) {
        if (screen->name() == QString::fromLocal8Bit(requestedScreenName)) {
          primaryScreen = screen;
          OPENAUTO_LOG(info) << "[AutoApp] Selecting display: " << requestedScreenName;
          break;
        }
      }
    }

    // Check if a primary screen was found
    if (primaryScreen) {
      // Get the geometry of the primary screen
      QRect screenGeometry = primaryScreen->geometry();
      width = screenGeometry.width();
      height = screenGeometry.height();
      OPENAUTO_LOG(info) << "[AutoApp] Using gemoetry from primary screen.";
    } else {
      OPENAUTO_LOG(info) << "[AutoApp] Unable to find primary screen, using default values.";
    }

    OPENAUTO_LOG(info) << "[AutoApp] Display width: " << width;
    OPENAUTO_LOG(info) << "[AutoApp] Display height: " << height;

    autoapp::ui::MainWindow mainWindow(configuration);
    if (primaryScreen != nullptr) {
      mainWindow.winId();
      if (mainWindow.windowHandle() != nullptr) {
        mainWindow.windowHandle()->setScreen(primaryScreen);
      }
      mainWindow.setGeometry(primaryScreen->geometry());
    }
    //mainWindow.setWindowFlags(Qt::WindowStaysOnTopHint);

    autoapp::ui::SettingsWindow settingsWindow(configuration);
    //settingsWindow.setWindowFlags(Qt::WindowStaysOnTopHint);

    settingsWindow.setFixedSize(width, height);
    settingsWindow.adjustSize();

    autoapp::configuration::RecentAddressesList recentAddressesList(7);
    recentAddressesList.read();

    aasdk::tcp::TCPWrapper tcpWrapper;
    autoapp::ui::ConnectDialog connectdialog(ioService, tcpWrapper, recentAddressesList);
    //connectdialog.setWindowFlags(Qt::WindowStaysOnTopHint);
    connectdialog.move((width - 500)/2,(height-300)/2);

    autoapp::ui::WarningDialog warningdialog;
    //warningdialog.setWindowFlags(Qt::WindowStaysOnTopHint);
    warningdialog.move((width - 500)/2,(height-300)/2);

    autoapp::ui::UpdateDialog updatedialog;
    //updatedialog.setWindowFlags(Qt::WindowStaysOnTopHint);
    updatedialog.setFixedSize(500, 260);
    updatedialog.move((width - 500)/2,(height-260)/2);

    QObject::connect(&mainWindow, &autoapp::ui::MainWindow::exit, []() { system("touch /tmp/shutdown"); std::exit(0); });
    QObject::connect(&mainWindow, &autoapp::ui::MainWindow::reboot, []() { system("touch /tmp/reboot"); std::exit(0); });
    QObject::connect(&mainWindow, &autoapp::ui::MainWindow::openSettings, &settingsWindow, &autoapp::ui::SettingsWindow::showFullScreen);
    QObject::connect(&mainWindow, &autoapp::ui::MainWindow::openSettings, &settingsWindow, &autoapp::ui::SettingsWindow::show_tab1);
    QObject::connect(&mainWindow, &autoapp::ui::MainWindow::openSettings, &settingsWindow, &autoapp::ui::SettingsWindow::loadSystemValues);
    QObject::connect(&mainWindow, &autoapp::ui::MainWindow::openConnectDialog, &connectdialog, &autoapp::ui::ConnectDialog::loadClientList);
    QObject::connect(&mainWindow, &autoapp::ui::MainWindow::openConnectDialog, &connectdialog, &autoapp::ui::ConnectDialog::exec);
    QObject::connect(&mainWindow, &autoapp::ui::MainWindow::openUpdateDialog, &updatedialog, &autoapp::ui::UpdateDialog::updateCheck);
    QObject::connect(&mainWindow, &autoapp::ui::MainWindow::openUpdateDialog, &updatedialog, &autoapp::ui::UpdateDialog::exec);

    if (configuration->showCursor() == false) {
        qApplication.setOverrideCursor(Qt::BlankCursor);
    } else {
        qApplication.setOverrideCursor(Qt::ArrowCursor);
    }

    QObject::connect(&mainWindow, &autoapp::ui::MainWindow::cameraHide, [&qApplication]() {
        system("/opt/crankshaft/cameracontrol.py Background &");
        OPENAUTO_LOG(debug) << "[AutoApp] Camera Background.";
    });

    QObject::connect(&mainWindow, &autoapp::ui::MainWindow::cameraShow, [&qApplication]() {
        system("/opt/crankshaft/cameracontrol.py Foreground &");
        OPENAUTO_LOG(debug) << "[AutoApp] Camera Foreground.";
    });

    QObject::connect(&mainWindow, &autoapp::ui::MainWindow::cameraPosYUp, [&qApplication]() {
        system("/opt/crankshaft/cameracontrol.py PosYUp &");
        OPENAUTO_LOG(debug) << "[AutoApp] Camera PosY up.";
    });

    QObject::connect(&mainWindow, &autoapp::ui::MainWindow::cameraPosYDown, [&qApplication]() {
        system("/opt/crankshaft/cameracontrol.py PosYDown &");
        OPENAUTO_LOG(debug) << "[AutoApp] Camera PosY down.";
    });

    QObject::connect(&mainWindow, &autoapp::ui::MainWindow::cameraZoomPlus, [&qApplication]() {
        system("/opt/crankshaft/cameracontrol.py ZoomPlus &");
        OPENAUTO_LOG(debug) << "[AutoApp] Camera Zoom plus.";
    });

    QObject::connect(&mainWindow, &autoapp::ui::MainWindow::cameraZoomMinus, [&qApplication]() {
        system("/opt/crankshaft/cameracontrol.py ZoomMinus &");
        OPENAUTO_LOG(debug) << "[AutoApp] Camera Zoom minus.";
    });

    QObject::connect(&mainWindow, &autoapp::ui::MainWindow::cameraRecord, [&qApplication]() {
        system("/opt/crankshaft/cameracontrol.py Record &");
        OPENAUTO_LOG(debug) << "[AutoApp] Camera Record.";
    });

    QObject::connect(&mainWindow, &autoapp::ui::MainWindow::cameraStop, [&qApplication]() {
        system("/opt/crankshaft/cameracontrol.py Stop &");
        OPENAUTO_LOG(debug) << "[AutoApp] Camera Stop.";
    });

    QObject::connect(&mainWindow, &autoapp::ui::MainWindow::cameraSave, [&qApplication]() {
        system("/opt/crankshaft/cameracontrol.py Save &");
        OPENAUTO_LOG(debug) << "[AutoApp] Camera Save.";
    });

    QObject::connect(&mainWindow, &autoapp::ui::MainWindow::TriggerScriptNight, [&qApplication]() {
        system("/opt/crankshaft/service_daynight.sh app night");
        OPENAUTO_LOG(debug) << "[AutoApp] MainWindow Night.";
    });

    QObject::connect(&mainWindow, &autoapp::ui::MainWindow::TriggerScriptDay, [&qApplication]() {
        system("/opt/crankshaft/service_daynight.sh app day");
        OPENAUTO_LOG(debug) << "[AutoApp] MainWindow Day.";
    });

    mainWindow.showFullScreen();
    mainWindow.setFixedSize(width, height);
    mainWindow.adjustSize();

    aasdk::usb::USBWrapper usbWrapper(usbContext);
    aasdk::usb::AccessoryModeQueryFactory queryFactory(usbWrapper, ioService);
    aasdk::usb::AccessoryModeQueryChainFactory queryChainFactory(usbWrapper, ioService, queryFactory);
    autoapp::service::ServiceFactory serviceFactory(ioService, configuration);
    autoapp::service::AndroidAutoEntityFactory androidAutoEntityFactory(ioService, configuration, serviceFactory);

    auto usbHub(std::make_shared<aasdk::usb::USBHub>(usbWrapper, ioService, queryChainFactory));
    auto connectedAccessoriesEnumerator(std::make_shared<aasdk::usb::ConnectedAccessoriesEnumerator>(usbWrapper, ioService, queryChainFactory));
    auto app = std::make_shared<autoapp::App>(ioService, usbWrapper, tcpWrapper, androidAutoEntityFactory, std::move(usbHub), std::move(connectedAccessoriesEnumerator));

    QObject::connect(&connectdialog, &autoapp::ui::ConnectDialog::connectionSucceed, [&app](auto socket) {
        app->start(std::move(socket));
    });

    QObject::connect(&mainWindow, &autoapp::ui::MainWindow::TriggerAppStart, [&app]() {
        OPENAUTO_LOG(debug) << "[AutoApp] TriggerAppStart: Manual start android auto.";
        try {
            app->disableAutostartEntity = false;
            app->resume();
            app->waitForUSBDevice();
        } catch (...) {
            OPENAUTO_LOG(error) << "[AutoApp] TriggerAppStart: app->waitForUSBDevice();";
        }
    });

    QObject::connect(&mainWindow, &autoapp::ui::MainWindow::TriggerAppStop, [&app]() {
        try {
            if (std::ifstream("/tmp/android_device")) {
                OPENAUTO_LOG(debug) << "[AutoApp] TriggerAppStop: Manual stop usb android auto.";
                app->disableAutostartEntity = true;
                system("/usr/local/bin/autoapp_helper usbreset");
                usleep(500000);
                try {
                    app->stop();
                    //app->pause();
                } catch (...) {
                    OPENAUTO_LOG(error) << "[AutoApp] TriggerAppStop: stop();";
                }

            } else {
                OPENAUTO_LOG(debug) << "[AutoApp] TriggerAppStop: Manual stop wifi android auto.";
                try {
                    app->onAndroidAutoQuit();
                    //app->pause();
                } catch (...) {
                    OPENAUTO_LOG(error) << "[Autoapp] TriggerAppStop: stop();";
                }

            }
        } catch (...) {
            OPENAUTO_LOG(error) << "[AutoApp] Exception in manual stop android auto.";
        }
    });

    QObject::connect(&mainWindow, &autoapp::ui::MainWindow::CloseAllDialogs, [&settingsWindow, &connectdialog, &updatedialog, &warningdialog]() {
        settingsWindow.close();
        connectdialog.close();
        warningdialog.close();
        updatedialog.close();
        OPENAUTO_LOG(debug) << "[AutoApp] Close all possible open dialogs.";
    });

    if (configuration->hideWarning() == false) {
        warningdialog.show();
    }

    app->waitForUSBDevice();

    auto result = qApplication.exec();

    ioService.stop();
    std::for_each(threadPool.begin(), threadPool.end(), std::bind(&std::thread::join, std::placeholders::_1));

    libusb_exit(usbContext);
    return result;
}
