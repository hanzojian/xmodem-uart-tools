# FCM362K Download Tool 工程代码详解

## 1. 工程定位与目标

本工程是一个基于 Python + Tkinter 的 Windows 串口工具，核心目标是：

- 提供稳定的串口收发调试能力
- 提供可用的 XMODEM 固件烧录能力
- 支持进入 BOOT、自动握手、烧录后启动应用
- 以单文件 EXE 方式分发，降低最终用户部署成本

当前主代码集中在 code/fcm362k_download_tool.py，一个文件内完成 UI、串口控制、线程调度与烧录流程。

## 2. 工程结构

- code/fcm362k_download_tool.py: 主程序，包含 GUI 与业务逻辑
- build_exe.bat: Windows 一键打包脚本
- requirements.txt: Python 依赖
- assets/app.ico: 程序图标
- version_info.txt: Windows 版本资源
- dist/FCM362K_Download_Tool.exe: 打包产物

## 3. 依赖与职责

requirements.txt 中核心依赖：

- pyserial: 串口通信
- xmodem: XMODEM 协议发送
- pyinstaller: 打包 EXE

模块职责分工：

- tkinter/ttk: 负责界面与交互组件
- threading + Event: 负责后台并发任务控制
- queue.Queue: 线程安全日志缓冲
- serial.Serial: 串口收发
- XMODEM: 数据块发送、重试、超时管理

## 4. 程序启动流程

入口函数 main 的流程：

1. 创建 Tk 根窗口
2. 初始化 DownloadToolGUI
3. 执行 detect_ports 自动扫描串口
4. 进入 root.mainloop 事件循环

DownloadToolGUI 初始化流程：

1. 窗口标题、尺寸、图标初始化
2. 各运行态成员变量初始化（串口、线程、事件、计数）
3. 创建 UI 绑定变量
4. 加载最近固件历史
5. 构建整套 UI
6. 启动日志队列刷新定时器（每 100ms）
7. 绑定窗口关闭事件

## 5. 全局状态设计

类中维护了几类关键状态：

### 5.1 串口与线程状态

- self.ser: serial.Serial 实例
- self.reader_thread / self.reader_stop: 普通接收线程及停止信号
- self.boot_thread / self.boot_stop / self.boot_active: BOOT 触发线程与状态
- self.burn_thread / self.burn_stop / self.burn_active: 烧录线程与状态

作用：避免 UI 线程阻塞，同时避免多个高风险动作冲突（如烧录时手动发送）。

### 5.2 UI 绑定变量

- 串口配置: port_var, baud_var, data_bits_var, parity_var, stop_bits_var
- 发送接收选项: hex_recv_var, hex_send_var, append_newline_var
- 交互选项: auto_send_var, log_timestamp_var, auto_scroll_log_var
- 计数显示: recv_count_var, send_count_var
- 状态显示: serial_status_var
- 烧录参数: file_var, recent_file_var, addr_var, erase_len_var
- 进度条: progress_var, progress_text_var

### 5.3 日志与历史状态

- self.log_queue: 跨线程日志队列
- self._log_at_line_start: 时间戳按行插入的状态位
- self.recent_files: 最近固件列表
- self._firmware_preview_map: 预览显示文本与真实路径映射

## 6. UI 实现总览

UI 被分为上中下三块：

- 左侧: 串口设置区
- 右侧: 数据接收/发送监视区
- 底部: 文件烧录区

构建方法对应：

- _build_ui: 总体容器布局
- _build_serial_panel: 串口设置区
- _build_monitor_panel: 接收与发送区
- _build_burn_panel: 烧录区

## 7. UI 分区详细解析

## 7.1 总体布局 _build_ui

布局方式：

- 最外层使用 ttk.Frame(container) 并 fill=both, expand=True
- top 区域左右分栏
- bottom 固定为烧录区

关键点：

- 左列串口设置固定宽度感知较强，右列监视区自适应扩展
- 窗口尺寸已放大到 1120x840，减少控件拥挤

## 7.2 串口设置区 _build_serial_panel

使用 grid 布局逐行构建：

- 检测串口按钮
- 串口选择下拉框
- 波特率、数据位、校验位、停止位
- 打开串口/关闭串口/进入BOOT 三按钮并排
- 串口状态文本
- 收发计数框

实现细节：

- 串口参数下拉默认值在 _build_vars 定义
- 串口状态颜色通过 ttk.Style 动态改变
- 计数框用于实时观察收发字节增长

## 7.3 数据接收区 + 数据发送区 _build_monitor_panel

### 接收区

组成：

- 右侧控制列（Hex接收、时间戳、自动滚动、保存日志、清除）
- 左侧文本框（recv_text）
- 可拖动纵向滚动条（tk.Scrollbar, width=14）

实现要点：

- 控制列宽度固定为 132，确保视觉稳定
- 文本区与滚动条绑定: yscrollcommand 与 yview 双向绑定
- 自动滚动由 auto_scroll_log_var 控制，日志刷新时决定是否 see(end)

### 发送区

组成：

- 右侧控制列（发送、Hex发送、ASCII自动回车、清除、定时发送）
- 左侧发送文本框（send_text）
- 纵向滚动条

定时发送控件结构：

- 勾选框: 定时发送
- 间隔输入框: auto_interval（默认 1000ms）
- 单位标签: ms

实现要点：

- 接收与发送区使用同样的控制列宽度，保证对齐
- 发送列不强行固定高度，避免定时发送被裁剪

## 7.4 文件烧录区 _build_burn_panel

组成：

- 文件选择行（Browse + 文件路径输入框）
- 预览选择行（最近/目录候选下拉 + 使用 + 刷新）
- 地址参数行（address, erase_length）
- 进度行（Progressbar + 百分比文本）
- 控制按钮行（开始、停止）

实现要点：

- 预览下拉显示为 文件名 + 大小 + 修改时间
- 下拉显示值通过 _firmware_preview_map 映射回真实路径

## 8. 日志系统实现

日志入口是 log(message)，它只做一件事：把消息放入线程安全队列。

UI 刷新由 _flush_log_queue 周期执行：

1. 取出队列中所有日志
2. 调用 _append_log_text 进行文本渲染
3. 若自动滚动开启，则滚动到末尾
4. 100ms 后再次调度

时间戳实现 _append_log_text：

- 支持按行添加毫秒级时间戳
- 使用 _log_at_line_start 避免分片日志导致时间戳错位

日志导出 save_recv_log：

- 读取接收框文本
- 使用保存对话框选路径
- UTF-8 写入 txt

## 9. 串口生命周期与状态显示

### 打开串口 open_serial

流程：

1. 获取真实串口名（支持 显示字符串 -> 设备名 映射）
2. 读取并转换参数（波特率、数据位、校验位、停止位）
3. 创建 serial.Serial
4. 更新状态文本与颜色
5. 启动后台接收线程

### 关闭串口 close_serial

流程：

1. 停止 BOOT 线程
2. 停止接收线程
3. 关闭串口对象
4. 恢复状态文本与颜色

状态颜色实现：

- 通过 ttk.Style 配置 SerialStatus.TLabel
- 递归遍历控件树找到对应 Label 后应用样式

## 10. 接收线程与收发逻辑

### 普通接收线程 _reader_loop

线程循环会在以下场景主动让出：

- 烧录中 burn_active: 避免与 XMODEM 抢占串口
- BOOT 触发中 boot_active: 避免干扰 BOOT 交互

接收数据后：

- 更新 recv_count_var
- 根据 Hex接收 选项决定展示格式
- 写入日志队列

### 手动发送 send_once

流程：

1. 校验串口已打开
2. 若烧录中则禁止手动发送
3. 解析发送内容 _parse_send_data
4. 写串口并更新已发送计数

_parse_send_data 细节：

- Hex发送模式: fromhex 解析
- ASCII 模式:
  - 支持把 0a/0x0a/\\x0a 视作单个 LF 字节
  - 可选自动追加 CRLF（ASCII自动回车）

## 11. 定时发送实现

核心方法：

- toggle_auto_send
- _auto_send_tick

机制：

- 勾选时立即触发一次 _auto_send_tick
- 每次 tick 先执行 send_once
- 再读取 auto_interval，最小限制 10ms
- 使用 root.after 递归调度下一次
- 取消勾选时 after_cancel 终止

优点：

- 全程在 Tk 事件循环中调度，不额外启线程
- 与界面事件天然兼容，结构简单

## 12. 进入 BOOT 的实现策略

入口方法 enter_boot_mode：

- 校验串口状态
- 避免与烧录线程并发
- 避免重复启动 BOOT 线程

执行线程 _boot_pulse_worker 核心策略：

1. 先探测是否已在 BOOT 提示符
2. 优先发送 reboot
3. reboot 后立即连续发送 0x0A 抢窗口
4. 监控关键回显
   - reboot 标记: mcu mode, count=, rstcause, bootrom
   - boot 标记: boot >, boot abort, receiving xmodem
5. 若检测到不支持 reboot 或超时无响应，提示手动复位并继续脉冲

这是一个 reboot-first + fallback 的容错设计。

## 13. XMODEM 烧录流程

入口 start_burn：

1. 防重复启动
2. 校验串口已开、文件存在、参数可解析
3. 自动关闭定时发送（防止握手污染）
4. 启动 _burn_worker 线程

_worker 主流程：

1. 打开固件文件，初始化总长度与已发统计
2. 调用 _wait_for_xmodem_ready 做握手
3. 构造 XMODEM(self._x_getc, self._x_putc)
4. 执行 modem.send
5. 等待下载完成回执 _wait_for_download_done
6. 进度置 100，发送运行命令 _run_firmware_after_burn

握手方法 _wait_for_xmodem_ready 的关键容错：

- 初始发送 x addr erase 命令
- 识别 Receiving XModem + 目标地址作为成功条件
- 若落在普通命令行，自动 reboot 后重试
- 若检测到残留 XMODEM 会话，先发送 CAN 终止再重试
- 超时时输出明确错误日志

停止逻辑 stop_burn：

- 设置 burn_stop
- 向串口发送多次 CAN 字节（0x18）用于终止会话

## 14. XMODEM 回调与进度计算

- _x_getc: 从串口读取指定长度，供 XMODEM 库拉取
- _x_putc: 向串口发送数据块，统计进度

进度计算依据首字节：

- SOH(0x01): 128 字节块
- STX(0x02): 1024 字节块

计算后通过 _set_progress 回到主线程更新 UI。

## 15. 烧录后启动应用

_run_firmware_after_burn：

1. 先发空行清理现场
2. 固定发送 g 0
3. 读取短时反馈并判定
   - goto / ready to boot / ver: / bootrom: 视为有效反馈
   - unknown command: 给出手动补救提示
   - 其他: 继续观察日志

## 16. 固件文件预览与历史

实现方法：

- _load_recent_files / _save_recent_files
- refresh_firmware_preview
- _format_firmware_display
- apply_preview_file

设计细节：

- 历史文件持久化在用户目录 .fcm362k_recent_files.json
- 候选来源 = 最近文件 + 当前目录 bin 文件
- 去重、按修改时间排序、最多 20 条

## 17. 关闭流程与资源回收

_on_close：

1. 关闭定时发送调度
2. 请求停止烧录
3. 关闭串口并回收线程
4. 销毁窗口

此流程保证退出时尽量不留下串口占用。

## 18. 打包流程说明

build_exe.bat 执行步骤：

1. 安装依赖
2. 清理 build、dist、spec
3. 使用 PyInstaller onefile 打包
4. 注入图标与版本信息

关键参数：

- --windowed: 无控制台窗口
- --onefile: 单文件分发
- --icon assets/app.ico: 程序图标
- --add-data "assets/app.ico;assets": onefile 运行时图标可访问
- --version-file version_info.txt: Windows 版本资源

## 19. UI 设计实现总结

当前 UI 的实现特点：

- 使用 ttk + tk 混合，兼顾样式统一与滚动条可控性
- 使用左右分栏 + 上下分区，功能区域清晰
- 接收/发送采用一致控制列宽度，视觉对齐
- 滚动条支持拖拽定位，适合长日志场景
- 定时发送与手动发送共存，并在烧录前自动防冲突

## 20. 后续可维护建议

建议按以下方向继续演进：

- 代码拆分为 ui、serial_service、burn_service、storage 四模块
- 增加统一日志级别（INFO/WARN/ERROR）过滤与导出选项
- 增加可选命令模板（如一键发送 x/h/reboot/g 0）
- 增加配置文件（窗口尺寸、默认波特率、历史上限）
- 增加最小化单元测试（参数解析、历史文件去重、命令构造）

---

本说明基于当前版本源码整理，可作为后续重构、交接与二次开发文档。
