#pragma once

#include <QByteArray>
#include <QElapsedTimer>
#include <QFile>

// 仅当 UART_STARTUP_TIMING 指向文件路径时输出启动阶段耗时，正常使用没有任何文件访问。
namespace StartupTiming {

inline QElapsedTimer &clock()
{
    static QElapsedTimer timer;
    return timer;
}

inline QByteArray &buffer()
{
    static QByteArray data;
    return data;
}

inline bool enabled()
{
    static const bool value = !qEnvironmentVariableIsEmpty("UART_STARTUP_TIMING");
    return value;
}

inline void mark(const char *phase)
{
    if (!enabled()) {
        return;
    }
    QByteArray &data = buffer();
    data.append(QByteArray::number(clock().isValid() ? clock().nsecsElapsed() / 1000000.0 : 0.0, 'f', 1));
    data.append(" ms  ");
    data.append(phase);
    data.append('\n');
}

inline void flush()
{
    if (!enabled()) {
        return;
    }
    QFile file(qEnvironmentVariable("UART_STARTUP_TIMING"));
    if (file.open(QIODevice::WriteOnly | QIODevice::Append)) {
        file.write(buffer());
        file.flush();
    }
    buffer().clear();
}

inline void begin()
{
    buffer().clear();
    clock().start();
    mark("main_enter");
}

} // namespace StartupTiming
