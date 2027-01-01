cmake_minimum_required(VERSION 3.21)

project(XmodemUartTools VERSION 0.2.34 LANGUAGES CXX)

include(CTest)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTORCC ON)

if(WIN32)
    # app.rc 以 UTF-8 保存（含中文版本信息），windres 默认按系统 ANSI 代码页解析会把中文变成乱码
    set(CMAKE_RC_FLAGS "${CMAKE_RC_FLAGS} --codepage=65001")
    # windres 不会为 ICON/清单自动生成文件依赖；显式跟踪，避免增量构建继续链接旧图标。
    set_property(SOURCE src/app.rc APPEND PROPERTY OBJECT_DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/assets/app.ico"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/app.manifest")
endif()

find_package(Qt6 6.8 REQUIRED COMPONENTS Core Widgets SerialPort)

set(UART_TOOL_SOURCES
    src/app.rc
    src/appconfig.cpp
    src/appconfig.h
    src/asynclogwriter.cpp
    src/asynclogwriter.h
    src/commandstore.cpp
    src/commandstore.h
    src/diagnostics.cpp
    src/diagnostics.h
    src/docsearch.cpp
    src/docsearch.h
    src/encodingutils.cpp
    src/encodingutils.h
    src/extcommandpanel.cpp
    src/extcommandpanel.h
    src/flashdump.cpp
    src/flashdump.h
    src/keywordconfigdialog.cpp
    src/keywordconfigdialog.h
    src/keywordhighlighter.cpp
    src/keywordhighlighter.h
    src/keywordstore.cpp
    src/keywordstore.h
    src/mainwindow.cpp
    src/mainwindow.h
    src/resources.qrc
    src/rxtextformat.h
    src/pythonscriptdialog.cpp
    src/pythonscriptdialog.h
    src/sendinputedit.h
    src/serialcontroller.cpp
    src/serialcontroller.h
    src/serialreceivequeue.cpp
    src/serialreceivequeue.h
    src/serialwritequeue.cpp
    src/serialwritequeue.h
    src/shareddata.cpp
    src/shareddata.h
    src/terminalview.cpp
    src/terminalview.h
    src/themeddialog.cpp
    src/themeddialog.h
    src/uartstore.cpp
    src/uartstore.h
    src/windowtitlebar.cpp
    src/windowtitlebar.h
    src/xmodemdialog.cpp
    src/xmodemdialog.h
    src/xmodemsession.cpp
    src/xmodemsession.h
)

# 内置字体约 15 MB，走 --binary 资源编译；放进普通 qrc 会先展开成上百 MB 的 C++ 源文件。
set(UART_TOOL_FONT_RESOURCES src/fonts.qrc)
qt_add_big_resources(UART_TOOL_FONT_RESOURCES src/fonts.qrc)

qt_add_executable(XmodemUartTools WIN32 src/main.cpp ${UART_TOOL_SOURCES} ${UART_TOOL_FONT_RESOURCES})
target_link_libraries(XmodemUartTools PRIVATE
    Qt6::Core
    Qt6::Widgets
    Qt6::SerialPort
    Qt6::Gui
)

# 自检用 DwmGetWindowAttribute 断言「窗口没有可见的非客户区边框」（顶部白边回归防护）
if(WIN32)
    target_link_libraries(XmodemUartTools PRIVATE dwmapi)
endif()

if(MINGW)
    # MinGW 默认把子系统版本写成 5.2（XP 时代），与 python 打包产物的 6.0 不一致，
    # Windows 会据此挂上兼容性 shim。Qt 6 只支持 Win10+，这里显式声明 6.0。
    target_link_options(XmodemUartTools PRIVATE
        -Wl,--major-subsystem-version=6
        -Wl,--minor-subsystem-version=0)
endif()

set_target_properties(XmodemUartTools PROPERTIES
    OUTPUT_NAME "uart-tool-cpp"
)

# 「关于」对话框显示的版本号单一来源：改上面的 project(VERSION ...) 即可
target_compile_definitions(XmodemUartTools PRIVATE APP_VERSION="${PROJECT_VERSION}")

if(BUILD_TESTING)
    qt_add_executable(uart-tool-core-tests
        tests/core_tests.cpp
        src/asynclogwriter.cpp
        src/asynclogwriter.h
        src/diagnostics.cpp
        src/diagnostics.h
        src/docsearch.cpp
        src/docsearch.h
        src/encodingutils.cpp
        src/encodingutils.h
        src/flashdump.cpp
        src/flashdump.h
        src/keywordhighlighter.cpp
        src/keywordhighlighter.h
        src/rxtextformat.h
        src/serialcontroller.cpp
        src/serialcontroller.h
        src/serialreceivequeue.cpp
        src/serialreceivequeue.h
        src/serialwritequeue.cpp
        src/serialwritequeue.h
        src/terminalview.cpp
        src/terminalview.h
        src/xmodemsession.cpp
        src/xmodemsession.h
    )
    target_include_directories(uart-tool-core-tests PRIVATE src)
    target_link_libraries(uart-tool-core-tests PRIVATE Qt6::Core Qt6::Widgets Qt6::SerialPort)
    add_test(NAME uart-tool-core-tests COMMAND uart-tool-core-tests)
    qt_add_executable(uart-tool-receive-tests tests/receive_tests.cpp tests/feature_tests.cpp tests/ansi_tests.cpp tests/xmodem_tests.cpp ${UART_TOOL_SOURCES})
    target_sources(uart-tool-receive-tests PRIVATE ${UART_TOOL_FONT_RESOURCES})
    target_include_directories(uart-tool-receive-tests PRIVATE src)
    target_link_libraries(uart-tool-receive-tests PRIVATE Qt6::Core Qt6::Widgets Qt6::SerialPort)
    target_compile_definitions(uart-tool-receive-tests PRIVATE APP_VERSION="${PROJECT_VERSION}")
    if(WIN32)
        target_link_libraries(uart-tool-receive-tests PRIVATE dwmapi)
    endif()
    add_test(NAME uart-tool-receive-tests COMMAND uart-tool-receive-tests)
    add_test(NAME uart-tool-xmodem-tests COMMAND uart-tool-receive-tests --xmodem-sim)
    set_tests_properties(uart-tool-receive-tests uart-tool-xmodem-tests PROPERTIES TIMEOUT 120)
    qt_add_executable(uart-tool-shared-data-tests
        tests/shareddata_tests.cpp
        src/appconfig.cpp src/appconfig.h
        src/asynclogwriter.cpp src/asynclogwriter.h
        src/commandstore.cpp src/commandstore.h
        src/keywordstore.cpp src/keywordstore.h
        src/shareddata.cpp src/shareddata.h
        src/uartstore.cpp src/uartstore.h
    )
    target_include_directories(uart-tool-shared-data-tests PRIVATE src)
    target_link_libraries(uart-tool-shared-data-tests PRIVATE Qt6::Core)
    add_test(NAME uart-tool-shared-data-tests COMMAND uart-tool-shared-data-tests)
    set_tests_properties(uart-tool-shared-data-tests PROPERTIES TIMEOUT 120)
    qt_add_executable(uart-tool-serial-tx-tests
        tests/serialwritequeue_tests.cpp
        src/serialwritequeue.cpp src/serialwritequeue.h
        src/serialcontroller.cpp src/serialcontroller.h
        src/serialreceivequeue.cpp src/serialreceivequeue.h
    )
    target_include_directories(uart-tool-serial-tx-tests PRIVATE src)
    target_link_libraries(uart-tool-serial-tx-tests PRIVATE Qt6::Core Qt6::SerialPort)
    add_test(NAME uart-tool-serial-tx-tests COMMAND uart-tool-serial-tx-tests)
    set_tests_properties(uart-tool-serial-tx-tests PROPERTIES TIMEOUT 120)
    qt_add_executable(uart-tool-ext-panel-tests
        tests/extpanel_tests.cpp
        src/appconfig.cpp src/appconfig.h
        src/diagnostics.cpp src/diagnostics.h
        src/encodingutils.cpp src/encodingutils.h
        src/extcommandpanel.cpp src/extcommandpanel.h
        src/shareddata.cpp src/shareddata.h
    )
    target_include_directories(uart-tool-ext-panel-tests PRIVATE src)
    target_link_libraries(uart-tool-ext-panel-tests PRIVATE Qt6::Core Qt6::Widgets)
    add_test(NAME uart-tool-ext-panel-tests COMMAND uart-tool-ext-panel-tests)
    set_tests_properties(uart-tool-ext-panel-tests PROPERTIES TIMEOUT 120)
endif()
