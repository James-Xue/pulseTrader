# Transport tests run against a scripted local QTcpServer: no engine, no
# network. The RPC sources are compiled directly into the test binary because
# the application target is an executable (not linkable) and its QML module
# requires every source to live in the executable.
qt_add_executable(tst_rpcclient
    tst_rpcclient.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/rpc/RpcClient.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/rpc/RpcError.cpp
)

target_include_directories(tst_rpcclient PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../src)

target_link_libraries(tst_rpcclient PRIVATE Qt6::Test Qt6::Network)

add_test(NAME rpcclient COMMAND tst_rpcclient)

# Vault cryptography and engine-config generation. The vault test runs against
# a temporary file; the config test never spawns a process.
qt_add_executable(tst_secretstore
    tst_secretstore.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/security/SecretStore.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/engine/EngineLauncher.cpp
    # EngineLauncher::stop() references EmbeddedEngine; without the standalone
    # client definition this file compiles the stub branch (available=false).
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/engine/EmbeddedEngine.cpp
)

set_target_properties(tst_secretstore PROPERTIES AUTOMOC ON)

target_include_directories(tst_secretstore PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../src)

target_link_libraries(tst_secretstore PRIVATE
    Qt6::Test Qt6::Core Qt6::Qml OpenSSL::Crypto)

# P4: EngineLauncher emits the [gt] section only when the client links the
# embedded GT runtime. Mirror that definition so the config test sees it.
if(TARGET pulse::gt)
    target_compile_definitions(tst_secretstore PRIVATE PULSE_EMBEDDED_GT=1)
endif()

add_test(NAME secretstore COMMAND tst_secretstore)

# Indicator math: pure functions over a kline array, no sockets and no engine.
qt_add_executable(tst_indicators
    tst_indicators.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/data/IndicatorEngine.cpp
)

target_include_directories(tst_indicators PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../src)

target_link_libraries(tst_indicators PRIVATE Qt6::Test Qt6::Core)

add_test(NAME indicators COMMAND tst_indicators)

# Data-server protocol: listener, sessions and NDJSON framing against an
# ephemeral loopback port. pollEngine is false in the test config, so the
# bundled MarketDataService never opens a socket to a live engine.
qt_add_executable(tst_dataserver
    tst_dataserver.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/data/DataServer.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/data/DataSession.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/data/MarketDataService.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/data/IndicatorEngine.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/rpc/RpcClient.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/rpc/RpcError.cpp
)

target_include_directories(tst_dataserver PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../src)

# Qt6::Qml is required because DataServer.hpp is a QML_ELEMENT header and
# pulls in qqmlregistration.h; this target generates no QML module.
target_link_libraries(tst_dataserver PRIVATE
    Qt6::Test Qt6::Core Qt6::Network Qt6::Qml)

add_test(NAME dataserver COMMAND tst_dataserver)

# AccountModel mapping: pure JSON in, properties out. Guards the futures
# top-level layout regression (see the header comment in the test).
qt_add_executable(tst_accountmodel
    tst_accountmodel.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/models/AccountModel.cpp
)

set_target_properties(tst_accountmodel PROPERTIES AUTOMOC ON)

target_include_directories(tst_accountmodel PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../src)

target_link_libraries(tst_accountmodel PRIVATE Qt6::Test Qt6::Core)

add_test(NAME accountmodel COMMAND tst_accountmodel)

# Per-market views: one polled source model, three filtered proxies. Pure
# in-memory, no sockets.
qt_add_executable(tst_marketfilter
    tst_marketfilter.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/models/JsonListModel.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/models/MarketFilterModel.cpp
)

set_target_properties(tst_marketfilter PROPERTIES AUTOMOC ON)

target_include_directories(tst_marketfilter PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../src)

target_link_libraries(tst_marketfilter PRIVATE Qt6::Test Qt6::Core)

add_test(NAME marketfilter COMMAND tst_marketfilter)

# Gold Traders page models: strategy list, exact-symbol filter, risk flatten
# and the selected instance's parameter order. Pure in-memory, no sockets.
qt_add_executable(tst_goldtraders
    tst_goldtraders.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/models/JsonListModel.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/models/SymbolFilterModel.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/models/RiskModel.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/models/StrategyParamsModel.cpp
    # Header-only Q_OBJECT subclass: listed so AUTOMOC generates its vtable.
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/models/StrategiesModel.hpp
)

set_target_properties(tst_goldtraders PROPERTIES AUTOMOC ON)

target_include_directories(tst_goldtraders PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../src)

target_link_libraries(tst_goldtraders PRIVATE Qt6::Test Qt6::Core)

add_test(NAME goldtraders COMMAND tst_goldtraders)

# Gold Traders end to end: a scripted loopback server answers the polled
# methods, so the array transport, selection and deferred parameter fetch are
# exercised together. The controller pulls in the market stream and every
# model it owns.
qt_add_executable(tst_enginecontroller
    tst_enginecontroller.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/engine/AccountControllers.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/engine/EngineController.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/market/MarketStream.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/market/CandleAggregator.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/data/IndicatorEngine.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/rpc/RpcClient.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/rpc/RpcError.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/models/JsonListModel.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/models/MarketFilterModel.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/models/AccountModel.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/models/RiskModel.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/models/SymbolFilterModel.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/models/StrategyParamsModel.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/models/PositionsModel.hpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/models/OrdersModel.hpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/models/ReportsModel.hpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/models/SignalsModel.hpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/models/StrategiesModel.hpp
)

set_target_properties(tst_enginecontroller PROPERTIES AUTOMOC ON)

target_include_directories(tst_enginecontroller PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../src)

target_link_libraries(tst_enginecontroller PRIVATE
    Qt6::Test Qt6::Core Qt6::Network Qt6::Qml)

add_test(NAME enginecontroller COMMAND tst_enginecontroller)

# Interface-language switching. The compiled catalog is embedded here exactly
# as the client embeds it, so the assertions exercise the shipping
# translations; QSettings is redirected to a temp directory inside the test.
qt_add_executable(tst_translator
    tst_translator.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/i18n/Translator.cpp
)

set_target_properties(tst_translator PROPERTIES AUTOMOC ON)

target_include_directories(tst_translator PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../src)

# The catalog-consistency test parses the .ts at run time and compares it with
# the committed .qm; ctest runs from the build directory, so the source path is
# baked in at configure time.
target_compile_definitions(tst_translator PRIVATE
    PULSE_TS_PATH="${CMAKE_CURRENT_SOURCE_DIR}/../translations/pulsetrader_zh_CN.ts")

target_link_libraries(tst_translator PRIVATE Qt6::Test Qt6::Core Qt6::Qml)

qt_add_resources(tst_translator "translations"
    PREFIX "/i18n"
    BASE "${CMAKE_CURRENT_SOURCE_DIR}/../translations"
    FILES "${CMAKE_CURRENT_SOURCE_DIR}/../translations/pulsetrader_zh_CN.qm")

add_test(NAME translator COMMAND tst_translator)

# 10-second candle aggregation: pure arithmetic over synthetic samples, no
# sockets and no clock.
qt_add_executable(tst_candleaggregator
    tst_candleaggregator.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/market/CandleAggregator.cpp
)

target_include_directories(tst_candleaggregator PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../src)

target_link_libraries(tst_candleaggregator PRIVATE Qt6::Test Qt6::Core)

add_test(NAME candleaggregator COMMAND tst_candleaggregator)

# Live market stream: a scripted loopback control socket answers get_market,
# so the test exercises the 1 Hz poll, freshness guard and OHLC folding
# without an engine process.
qt_add_executable(tst_marketstream
    tst_marketstream.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/market/MarketStream.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/market/CandleAggregator.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/data/IndicatorEngine.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/rpc/RpcClient.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/rpc/RpcError.cpp
)

set_target_properties(tst_marketstream PROPERTIES AUTOMOC ON)

target_include_directories(tst_marketstream PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../src)

target_link_libraries(tst_marketstream PRIVATE
    Qt6::Test Qt6::Core Qt6::Network)

add_test(NAME marketstream COMMAND tst_marketstream)

# Account profile validation: the vault is created under a temporary
# QStandardPaths test directory, so no operator credentials are touched.
qt_add_executable(tst_accountservice
    tst_accountservice.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/account/AccountService.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/security/SecretStore.cpp
)

set_target_properties(tst_accountservice PROPERTIES AUTOMOC ON)

target_include_directories(tst_accountservice PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../src)

target_link_libraries(tst_accountservice PRIVATE
    Qt6::Test Qt6::Core OpenSSL::Crypto)

add_test(NAME accountservice COMMAND tst_accountservice)

# XAU pack dashboard switches: the two real-account toggles are mutually
# exclusive and the control file is normalized on load. The test redirects the
# control-file path with PULSE_XAU_PACK_CONTROL to a temporary directory.
qt_add_executable(tst_packcontrol
    tst_packcontrol.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/pack/PackControl.cpp
)

set_target_properties(tst_packcontrol PROPERTIES AUTOMOC ON)

target_include_directories(tst_packcontrol PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../src)

target_link_libraries(tst_packcontrol PRIVATE Qt6::Test Qt6::Core Qt6::Qml)

add_test(NAME packcontrol COMMAND tst_packcontrol)

# Close-to-tray policy: QWindow close interception, tray menu actions and the
# quit signal. The custom main forces the offscreen QPA plugin so the test
# never registers an icon in the operator's real panel; tray availability is
# injected through TrayController's test seam.
qt_add_executable(tst_traycontroller
    tst_traycontroller.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/system/TrayController.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/i18n/Translator.cpp
)

set_target_properties(tst_traycontroller PROPERTIES AUTOMOC ON)

target_include_directories(tst_traycontroller PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../src)

target_link_libraries(tst_traycontroller PRIVATE
    Qt6::Test Qt6::Core Qt6::Gui Qt6::Widgets Qt6::Qml)

qt_add_resources(tst_traycontroller "translations"
    PREFIX "/i18n"
    BASE "${CMAKE_CURRENT_SOURCE_DIR}/../translations"
    FILES "${CMAKE_CURRENT_SOURCE_DIR}/../translations/pulsetrader_zh_CN.qm")

# The same fallback icon path the client embeds; keeps the test log free of
# "No Icon set" warnings without touching the real desktop tray.
qt_add_resources(tst_traycontroller "app_icon"
    PREFIX "/qt/qml/Pulse/Client/resources/icons"
    BASE "${CMAKE_CURRENT_SOURCE_DIR}/../resources/icons"
    FILES "${CMAKE_CURRENT_SOURCE_DIR}/../resources/icons/app.svg")

add_test(NAME traycontroller COMMAND tst_traycontroller)

# QML regression tests (requirements #13, #14, #35). Run offscreen through the
# Qt 6.12 qmltestrunner tool target; never the Qt 5 qmltestrunner on PATH.
# The generated build-tree Pulse.Client qmldir has `prefer :/qt/qml/...` and
# points into the app's compiled resources, which a standalone qmltestrunner
# process lacks; stage a prefer-free module from the real source QML instead.
find_package(Qt6 6.12 REQUIRED COMPONENTS QmlTools)
if(NOT TARGET Qt6::qmltestrunner)
    message(FATAL_ERROR "Qt6 qmltestrunner target not found (QmlTools component)")
endif()

set(PULSE_QMLTEST_IMPORT_ROOT "${CMAKE_CURRENT_BINARY_DIR}/qmltest-import")
set(PULSE_QMLTEST_MODULE_DIR "${PULSE_QMLTEST_IMPORT_ROOT}/Pulse/Client")
set(PULSE_QMLTEST_QML_SOURCE "${CMAKE_CURRENT_SOURCE_DIR}/..")

# Hermetic HOME/XDG roots for the QML and vault tests: nothing may read or
# write the operator's real ~/.config/pulseTrader, ~/.local/share or ~/.qttest.
set(PULSE_QT_TEST_HOME "${CMAKE_CURRENT_BINARY_DIR}/test-home")
file(MAKE_DIRECTORY
    "${PULSE_QT_TEST_HOME}/config"
    "${PULSE_QT_TEST_HOME}/data"
    "${PULSE_QT_TEST_HOME}/cache")
set(PULSE_QT_TEST_ENV
    "HOME=${PULSE_QT_TEST_HOME}"
    "XDG_CONFIG_HOME=${PULSE_QT_TEST_HOME}/config"
    "XDG_DATA_HOME=${PULSE_QT_TEST_HOME}/data"
    "XDG_CACHE_HOME=${PULSE_QT_TEST_HOME}/cache")

set(PULSE_QMLTEST_STAGED_QML
    qml/Style.qml
    qml/components/ClipboardNotifier.qml
    qml/components/SelectableText.qml
    qml/components/MacSegmentedControl.qml
    qml/components/MacTextField.qml
    qml/components/MacCheckBox.qml
    qml/components/MacButton.qml
    qml/components/ConfirmDialog.qml
    qml/components/TrafficLights.qml
    qml/pages/ProfilePage.qml
)
foreach(rel IN LISTS PULSE_QMLTEST_STAGED_QML)
    configure_file("${PULSE_QMLTEST_QML_SOURCE}/${rel}"
                   "${PULSE_QMLTEST_MODULE_DIR}/${rel}" COPYONLY)
endforeach()
configure_file("${CMAKE_CURRENT_SOURCE_DIR}/qml/stubs/EngineController.qml"
               "${PULSE_QMLTEST_MODULE_DIR}/qml/EngineController.qml" COPYONLY)
configure_file("${CMAKE_CURRENT_SOURCE_DIR}/qml/PulseClient.qmldir"
               "${PULSE_QMLTEST_MODULE_DIR}/qmldir" COPYONLY)

function(pulse_add_qml_test name qml_file)
    add_test(NAME ${name}
        COMMAND $<TARGET_FILE:Qt6::qmltestrunner>
                -import "${PULSE_QMLTEST_IMPORT_ROOT}"
                -input "${CMAKE_CURRENT_SOURCE_DIR}/qml/${qml_file}")
    set_tests_properties(${name} PROPERTIES
        ENVIRONMENT "QT_QPA_PLATFORM=offscreen;${PULSE_QT_TEST_ENV}"
        TIMEOUT 60)
endfunction()

pulse_add_qml_test(qml_trafficlights tst_trafficlights.qml)
pulse_add_qml_test(qml_vaultauto_profile tst_vaultauto_profile.qml)

# Vault auto-unlock regression (requirements #13, #35): the real AccountService
# and SecretStore run against a QStandardPaths test-mode vault; passwords are
# generated at runtime and never stored in the repository.
qt_add_executable(tst_vaultautounlock
    tst_vaultautounlock.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/account/AccountService.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/security/SecretStore.cpp
)

set_target_properties(tst_vaultautounlock PROPERTIES AUTOMOC ON)

target_include_directories(tst_vaultautounlock PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../src)

target_link_libraries(tst_vaultautounlock PRIVATE
    Qt6::Test Qt6::Core OpenSSL::Crypto)

add_test(NAME vaultautounlock COMMAND tst_vaultautounlock)
set_tests_properties(vaultautounlock PROPERTIES
    ENVIRONMENT "${PULSE_QT_TEST_ENV}"
    TIMEOUT 120)
