# XMODEM 移植指南

[会话实现](src/xmodemsession.cpp)把设备 BOOT 准备和 XMODEM 发送分开。XMODEM 的 ACK/NAK、CRC、EOT 逻辑可以作为移植参考；复位、Flash 配置、擦除和运行命令依赖具体设备，不能照搬到其它固件。

- [会话接口](src/xmodemsession.h)区分完整烧录和只传输模式。只传输要求设备已经进入接收态；配置了运行命令时，它在传输成功后发送。
- [串口控制器](src/serialcontroller.cpp)负责串口线程。独占传输期间暂停普通接收，结束后恢复；应用不要在同一时段向该口发普通指令。
- [XMODEM 模拟测试](tests/xmodem_tests.cpp)覆盖不需要硬件的传输路径。`uart-tool-receive-tests.exe --xmodem-sim` 可运行它；目标板握手、擦除、启动和恢复行为仍应单独验证。
