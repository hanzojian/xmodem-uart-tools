【工具】FCM362K 串口调试与 XMODEM 烧录工具
【版本】v2.0.0
【适用系统】Windows

一、功能说明
1. 支持串口检测、打开/关闭串口、文本/HEX收发、定时发送。
2. 支持通过 XMODEM 协议烧录固件（BIN 文件）。
3. 支持设置烧录地址和擦除长度，支持进度显示与中断。
4. 支持自动握手流程，等待设备进入 XMODEM 接收状态。

二、运行方式（源码）
说明：本节仅用于开发和重新打包。如果你是把工具给别人使用，可直接看第三节，最终用户不需要安装 Python。

1. 安装 Python 3.9+（建议 3.10 或 3.11）。
2. 在项目根目录执行：

	py -m pip install -r requirements.txt

3. 启动工具：

	py code\fcm362k_download_tool.py

三、打包为 EXE（推荐）
项目已提供一键打包脚本 [build_exe.bat](build_exe.bat)。
打包时会注入版本资源 [version_info.txt](version_info.txt)，其中 ProductName 固定为 Quectel 开头，便于企业策略统一放行。

1. 双击运行 build_exe.bat，或在终端执行：

	build_exe.bat

2. 打包成功后，生成文件：

	dist\FCM362K_Download_Tool.exe

3. 分发给最终用户时：

	只需要把 dist\FCM362K_Download_Tool.exe 发给对方即可。
	对方不需要安装 Python，也不需要执行 pip install 或 build_exe.bat。
	当前仅输出单文件 EXE，不再提供 onedir 目录版本。

四、典型烧录步骤
1. 点击“检测串口”，选择目标 COM 口。
2. 设置串口参数（默认 921600, 8N1）。
3. 点击“打开串口”。
4. 选择固件 BIN 文件。
5. 设置 address（默认 0x8000000）和 erase_length（默认 0x377000）。
6. 点击“开始”，等待进度到 100%。

五、注意事项
1. 烧录期间，工具会临时暂停普通串口接收线程，避免与 XMODEM 数据冲突。
2. 若设备未进入接收状态，请检查设备端命令提示、串口连接和波特率。
3. 如被杀毒软件误报，可将 dist 目录加入白名单后重试。