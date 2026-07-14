import os
import queue
import json
import sys
import threading
import time
from collections import deque
from datetime import datetime

from PySide6.QtCore import QTimer, Qt, Signal
from PySide6.QtGui import QIcon, QTextCursor, QTextDocument, QTextCharFormat, QColor, QPalette, QKeySequence, QShortcut
from PySide6.QtWidgets import (
    QApplication,
    QCheckBox,
    QComboBox,
    QFileDialog,
    QFrame,
    QGridLayout,
    QGroupBox,
    QHBoxLayout,
    QLabel,
    QLineEdit,
    QMainWindow,
    QMessageBox,
    QPushButton,
    QProgressBar,
    QTextEdit,
    QVBoxLayout,
    QWidget,
)

import serial
from serial.tools import list_ports
from xmodem import XMODEM


TOOL_VERSION = "2.0.18"
DEFAULT_RECV_LOG_LIMIT_BYTES = 5 * 1024 * 1024


def _resolve_icon_path():
    base_dir = getattr(sys, "_MEIPASS", os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
    exe_dir = os.path.dirname(os.path.abspath(sys.executable)) if getattr(sys, "frozen", False) else base_dir
    candidates = [
        os.path.join(base_dir, "assets", "app_second.ico"),
        os.path.join(exe_dir, "assets", "app_second.ico"),
        os.path.join(base_dir, "assets", "app_fixed.ico"),
        os.path.join(base_dir, "assets", "app.ico"),
        os.path.join(exe_dir, "assets", "app_fixed.ico"),
        os.path.join(exe_dir, "assets", "app.ico"),
    ]
    for path in candidates:
        if os.path.isfile(path):
            return path
    return ""


def _resolve_app_icon():
    icon_path = _resolve_icon_path()
    if icon_path:
        icon = QIcon(icon_path)
        if not icon.isNull():
            return icon

    if os.name == "nt":
        exe_icon = QIcon(sys.executable)
        if not exe_icon.isNull():
            return exe_icon

    return QIcon()


def _apply_light_theme(app):
    app.setStyle("Fusion")
    pal = QPalette()
    pal.setColor(QPalette.Window, QColor(245, 245, 245))
    pal.setColor(QPalette.WindowText, QColor(0, 0, 0))
    pal.setColor(QPalette.Base, QColor(255, 255, 255))
    pal.setColor(QPalette.AlternateBase, QColor(245, 245, 245))
    pal.setColor(QPalette.ToolTipBase, QColor(255, 255, 220))
    pal.setColor(QPalette.ToolTipText, QColor(0, 0, 0))
    pal.setColor(QPalette.Text, QColor(0, 0, 0))
    pal.setColor(QPalette.Button, QColor(240, 240, 240))
    pal.setColor(QPalette.ButtonText, QColor(0, 0, 0))
    pal.setColor(QPalette.BrightText, QColor(255, 0, 0))
    pal.setColor(QPalette.Highlight, QColor(52, 152, 219))
    pal.setColor(QPalette.HighlightedText, QColor(255, 255, 255))
    app.setPalette(pal)


class ReceiveLogTextEdit(QTextEdit):
    def __init__(self, full_text_provider, parent=None):
        super().__init__(parent)
        self._full_text_provider = full_text_provider

    def _is_select_all(self):
        cur = self.textCursor()
        if not cur.hasSelection():
            return False
        doc_end = max(0, self.document().characterCount() - 1)
        return cur.selectionStart() == 0 and cur.selectionEnd() >= doc_end

    def _copy_all_from_provider(self):
        text = self._full_text_provider() if callable(self._full_text_provider) else ""
        QApplication.clipboard().setText(text)

    def copy(self):
        if self._is_select_all():
            self._copy_all_from_provider()
            return
        super().copy()

    def keyPressEvent(self, event):
        if event.matches(QKeySequence.Copy):
            if self._is_select_all():
                self._copy_all_from_provider()
                event.accept()
                return
        super().keyPressEvent(event)


class DownloadToolGUI(QMainWindow):
    progress_signal = Signal(int, int, int)
    burn_finished_signal = Signal()

    def __init__(self):
        super().__init__()
        self.setWindowTitle(f"FCM362K 烧录工具 v{TOOL_VERSION}")
        self.resize(1080, 760)
        self._set_window_icon()

        self.ser = None
        self.reader_thread = None
        self.reader_stop = threading.Event()

        self.burn_thread = None
        self.burn_stop = threading.Event()
        self.burn_active = threading.Event()
        self.boot_thread = None
        self.boot_stop = threading.Event()
        self.boot_active = threading.Event()
        self.sent_bytes = 0
        self.total_bytes = 0

        self.log_queue = queue.Queue()
        self.auto_send_timer = QTimer(self)
        self.auto_send_timer.timeout.connect(self._auto_send_tick)
        self.recent_files = []
        self.deleted_preview_files = []
        self._firmware_preview_map = {}
        self._log_at_line_start = True
        self._disconnect_handled = False
        self._queued_run_cmd = False
        self._xmodem_prefetched = b""
        self._recv_count_pending = 0
        self.recv_count = 0
        self.send_count = 0
        self._pending_disconnect_reason = ""
        self._state_lock = threading.Lock()
        self.progress_signal.connect(self._apply_progress)
        self.burn_finished_signal.connect(self._on_burn_finished)
        self._search_index = -1
        self._search_prev_index = -1
        self._search_current_keyword = ""
        self._search_cursors = []
        self._search_extra_selections = []
        self.recent_commands = []  # 存储最近使用的命令
        self.max_recv_log_bytes = DEFAULT_RECV_LOG_LIMIT_BYTES
        self._queued_log_bytes = 0
        self._full_log_parts = deque()
        self._full_log_bytes = 0
        self._realtime_log_enabled = False
        self._realtime_log_path = ""
        self._realtime_log_fp = None
        self._realtime_log_lock = threading.Lock()
        self._realtime_log_error = ""

        self._build_ui()
        self._load_recent_files()
        self._load_deleted_preview_files()
        self._load_recent_commands()
        self.refresh_firmware_preview()
        self._set_status_color(False)
        self._move_to_primary_screen_center()

        self.flush_timer = QTimer(self)
        self.flush_timer.timeout.connect(self._flush_log_queue)
        self.flush_timer.start(100)

    def _set_window_icon(self):
        icon = _resolve_app_icon()
        if not icon.isNull():
            self.setWindowIcon(icon)

    def _move_to_primary_screen_center(self):
        screen = QApplication.primaryScreen()
        if not screen:
            return

        area = screen.availableGeometry()
        x = area.x() + max(0, (area.width() - self.width()) // 2)
        y = area.y() + max(0, (area.height() - self.height()) // 2)
        self.move(x, y)

    def _text_size_bytes(self, text):
        if not text:
            return 0
        return len(text.encode("utf-8", errors="ignore"))

    def _trim_full_log_cache(self):
        while self._full_log_bytes > self.max_recv_log_bytes and self._full_log_parts:
            removed = self._full_log_parts.popleft()
            self._full_log_bytes -= self._text_size_bytes(removed)
        if self._full_log_bytes < 0:
            self._full_log_bytes = 0

    def _trim_recv_document(self):
        doc = self.recv_text.document()
        visible_chars = max(0, doc.characterCount() - 1)
        overflow = visible_chars - self.max_recv_log_bytes
        if overflow <= 0:
            return

        trim_cur = QTextCursor(doc)
        trim_cur.movePosition(QTextCursor.Start)
        trim_cur.movePosition(QTextCursor.Right, QTextCursor.KeepAnchor, overflow)
        trim_cur.removeSelectedText()

    def _build_ui(self):
        central = QWidget(self)
        self.setCentralWidget(central)
        root_layout = QVBoxLayout(central)

        top = QHBoxLayout()
        root_layout.addLayout(top, stretch=1)

        left = self._build_serial_panel()
        right = self._build_monitor_panel()
        top.addWidget(left)
        top.addWidget(right, stretch=1)

        burn = self._build_burn_panel()
        root_layout.addWidget(burn)

    def _build_serial_panel(self):
        box = QGroupBox("串口设置")
        layout = QGridLayout(box)
        layout.setVerticalSpacing(3)
        layout.setContentsMargins(6, 6, 6, 6)
        layout.setHorizontalSpacing(4)

        row = 0
        detect_btn = QPushButton("检测串口")
        detect_btn.setFixedHeight(26)
        detect_btn.clicked.connect(self.detect_ports)
        layout.addWidget(detect_btn, row, 0, 1, 2)

        row += 1
        layout.addWidget(QLabel("串口:"), row, 0)
        self.port_combo = QComboBox()
        self.port_combo.setFixedHeight(22)
        layout.addWidget(self.port_combo, row, 1)

        row += 1
        layout.addWidget(QLabel("波特:"), row, 0)
        self.baud_combo = QComboBox()
        self.baud_combo.setFixedHeight(22)
        self.baud_combo.addItems(["9600", "115200", "460800", "921600", "1500000", "2000000", "3000000"])
        self.baud_combo.setCurrentText("921600")
        layout.addWidget(self.baud_combo, row, 1)

        row += 1
        layout.addWidget(QLabel("数据:"), row, 0)
        self.data_bits_combo = QComboBox()
        self.data_bits_combo.setFixedHeight(22)
        self.data_bits_combo.addItems(["5", "6", "7", "8"])
        self.data_bits_combo.setCurrentText("8")
        layout.addWidget(self.data_bits_combo, row, 1)

        row += 1
        layout.addWidget(QLabel("校验:"), row, 0)
        self.parity_combo = QComboBox()
        self.parity_combo.setFixedHeight(22)
        self.parity_combo.addItems(["N", "E", "O"])
        self.parity_combo.setCurrentText("N")
        layout.addWidget(self.parity_combo, row, 1)

        row += 1
        layout.addWidget(QLabel("停止:"), row, 0)
        self.stop_bits_combo = QComboBox()
        self.stop_bits_combo.setFixedHeight(22)
        self.stop_bits_combo.addItems(["1", "1.5", "2"])
        self.stop_bits_combo.setCurrentText("1")
        layout.addWidget(self.stop_bits_combo, row, 1)

        row += 1
        btn_row = QHBoxLayout()
        btn_row.setContentsMargins(0, 0, 0, 0)
        btn_row.setSpacing(3)
        self.open_btn = QPushButton("打开")
        self.close_btn = QPushButton("关闭")
        self.boot_btn = QPushButton("BOOT")
        self.open_btn.setFixedHeight(28)
        self.close_btn.setFixedHeight(28)
        self.boot_btn.setFixedHeight(28)
        self.open_btn.setStyleSheet(
            "QPushButton { background: #3498db; color: white; font-weight: bold; border-radius: 4px; }"
            "QPushButton:hover { background: #2980b9; }"
            "QPushButton:disabled { background: #bdc3c7; color: #7f8c8d; }"
        )
        self.close_btn.setStyleSheet(
            "QPushButton { background: #e74c3c; color: white; font-weight: bold; border-radius: 4px; }"
            "QPushButton:hover { background: #c0392b; }"
            "QPushButton:disabled { background: #bdc3c7; color: #7f8c8d; }"
        )
        self.boot_btn.setStyleSheet(
            "QPushButton { background: #9b59b6; color: white; font-weight: bold; border-radius: 4px; }"
            "QPushButton:hover { background: #8e44ad; }"
            "QPushButton:disabled { background: #bdc3c7; color: #7f8c8d; }"
        )
        self.open_btn.clicked.connect(self.open_serial)
        self.close_btn.clicked.connect(self.close_serial)
        self.boot_btn.clicked.connect(self.enter_boot_mode)
        self.close_btn.setEnabled(False)
        btn_row.addWidget(self.open_btn)
        btn_row.addWidget(self.close_btn)
        btn_row.addWidget(self.boot_btn)
        layout.addLayout(btn_row, row, 0, 1, 2)

        row += 1
        self.serial_status_label = QLabel("串口未打开")
        self.serial_status_label.setAlignment(Qt.AlignCenter)
        self.serial_status_label.setFixedHeight(36)
        self.serial_status_label.setStyleSheet(
            "font-size: 14px; font-weight: bold; color: #c0392b; "
            "background: #fdf2f0; border: 2px solid #e74c3c; border-radius: 4px; padding: 2px;"
        )
        layout.addWidget(self.serial_status_label, row, 0, 1, 2)

        box.setMaximumWidth(280)
        return box

    def _build_monitor_panel(self):
        box = QWidget()
        layout = QVBoxLayout(box)

        recv_group = QGroupBox("数据接收")
        recv_layout = QVBoxLayout(recv_group)
        recv_ctrl = QHBoxLayout()
        self.hex_recv_check = QCheckBox("Hex接收")
        self.log_ts_check = QCheckBox("时间戳(ms)")
        self.log_ts_check.setChecked(True)
        self.auto_scroll_check = QCheckBox("自动滚动")
        self.auto_scroll_check.setChecked(True)
        self.inline_count_label = QLabel("收:0  发:0")
        self.inline_count_label.setStyleSheet("color:#1a6496; font-weight:bold;")
        clear_inline_cnt_btn = QPushButton("清空计数")
        clear_inline_cnt_btn.setFixedHeight(22)
        clear_inline_cnt_btn.clicked.connect(self.clear_serial_counts)
        self.realtime_save_btn = QPushButton("保存到文件(实时追加)")
        self.realtime_save_btn.setCheckable(True)
        self.realtime_save_btn.toggled.connect(self.toggle_realtime_log_file)
        save_btn = QPushButton("保存缓冲日志(5MB)")
        save_btn.setToolTip("导出当前接收缓冲区日志，缓冲区上限为 5MB")
        self.realtime_save_btn.setToolTip("开启后日志会持续追加写入文件，适合大数据压测")
        clear_recv_btn = QPushButton("清除")
        save_btn.clicked.connect(self.save_recv_log)
        clear_recv_btn.clicked.connect(self.clear_recv)
        recv_ctrl.addWidget(self.hex_recv_check)
        recv_ctrl.addWidget(self.log_ts_check)
        recv_ctrl.addWidget(self.auto_scroll_check)
        recv_ctrl.addWidget(self.inline_count_label)
        recv_ctrl.addWidget(clear_inline_cnt_btn)
        recv_ctrl.addStretch(1)
        recv_ctrl.addWidget(self.realtime_save_btn)
        recv_ctrl.addWidget(save_btn)
        recv_ctrl.addWidget(clear_recv_btn)
        recv_layout.addLayout(recv_ctrl)

        # 搜索栏
        search_frame = QFrame()
        search_frame.setFrameShape(QFrame.StyledPanel)
        search_frame.setStyleSheet(
            "QFrame { background: #f0f4f8; border: 1px solid #c8d6e0; border-radius: 4px; padding: 0px; }"
        )
        sf_layout = QHBoxLayout(search_frame)
        sf_layout.setContentsMargins(8, 4, 8, 4)
        sf_layout.setSpacing(6)

        lbl_icon = QLabel("🔍")
        lbl_icon.setStyleSheet("border:none; background:transparent; font-size:13px;")
        self.search_combo = QComboBox()
        self.search_combo.setEditable(True)
        self.search_combo.setInsertPolicy(QComboBox.NoInsert)
        self.search_combo.setMinimumWidth(180)
        self.search_combo.lineEdit().setPlaceholderText("搜索关键词...")
        self.search_combo.lineEdit().returnPressed.connect(self.search_keyword)
        self.search_combo.activated.connect(self.search_keyword)

        btn_search = QPushButton("查找")
        btn_search.setFixedWidth(52)
        btn_search.clicked.connect(self.search_keyword)
        btn_prev = QPushButton("↑ 上一个")
        btn_prev.setFixedWidth(68)
        btn_prev.clicked.connect(self.search_prev)
        btn_next = QPushButton("↓ 下一个")
        btn_next.setFixedWidth(68)
        btn_next.clicked.connect(self.search_next)
        self.search_case_check = QCheckBox("区分大小写")
        self.search_case_check.setStyleSheet("border:none; background:transparent;")
        btn_clear_hl = QPushButton("✕ 清除")
        btn_clear_hl.setFixedWidth(56)
        btn_clear_hl.clicked.connect(self.clear_search_highlight)

        sep = QFrame()
        sep.setFrameShape(QFrame.VLine)
        sep.setStyleSheet("color: #c0c0c0; background: transparent; border: none; border-left: 1px solid #c0c0c0;")

        self.search_count_label = QLabel("0 / 0")
        self.search_count_label.setMinimumWidth(48)
        self.search_count_label.setAlignment(Qt.AlignCenter)
        self.search_count_label.setStyleSheet(
            "color: #1a6496; font-weight: bold; border: none; background: transparent;"
        )

        sf_layout.addWidget(lbl_icon)
        sf_layout.addWidget(self.search_combo, 1)
        sf_layout.addWidget(btn_search)
        sf_layout.addWidget(btn_prev)
        sf_layout.addWidget(btn_next)
        sf_layout.addWidget(self.search_case_check)
        sf_layout.addWidget(sep)
        sf_layout.addWidget(btn_clear_hl)
        sf_layout.addWidget(self.search_count_label)
        recv_layout.addWidget(search_frame)

        self.recv_text = ReceiveLogTextEdit(self._get_full_log_text)
        self.recv_text.setReadOnly(True)
        self.copy_shortcut = QShortcut(QKeySequence.Copy, self.recv_text)
        self.copy_shortcut.activated.connect(self.recv_text.copy)
        self.copy_insert_shortcut = QShortcut(QKeySequence("Ctrl+Insert"), self.recv_text)
        self.copy_insert_shortcut.activated.connect(self.recv_text.copy)
        recv_layout.addWidget(self.recv_text, 1)

        layout.addWidget(recv_group, stretch=1)

        send_group = QGroupBox("数据发送")
        send_layout = QVBoxLayout(send_group)
        self.send_text = QTextEdit()
        self.send_text.setFixedHeight(70)
        send_layout.addWidget(self.send_text)

        send_cmd_row = QHBoxLayout()
        send_cmd_row.addWidget(QLabel("常用命令:"))
        self.common_cmd_combo = QComboBox()
        self.common_cmd_combo.addItems(
            [
                "-- 请选择 --",
                "reboot",
                "help",
                "f 1 3 1 2 1",
                "f 3",
                "x 8000000 377000",
                "g 8000000",
            ]
        )
        load_cmd_btn = QPushButton("载入")
        load_cmd_btn.clicked.connect(self.load_common_command)
        quick_send_btn = QPushButton("快速发送")
        quick_send_btn.clicked.connect(self.send_common_command)
        delete_cmd_btn = QPushButton("删除")
        delete_cmd_btn.clicked.connect(self.delete_common_command)
        send_cmd_row.addWidget(self.common_cmd_combo, 1)
        send_cmd_row.addWidget(load_cmd_btn)
        send_cmd_row.addWidget(quick_send_btn)
        send_cmd_row.addWidget(delete_cmd_btn)
        send_layout.addLayout(send_cmd_row)

        send_ctrl = QHBoxLayout()
        send_btn = QPushButton("发送")
        send_btn.clicked.connect(self.send_once)
        self.hex_send_check = QCheckBox("Hex发送")
        self.append_newline_check = QCheckBox("ASCII自动回车")
        self.append_newline_check.setChecked(True)
        clear_send_btn = QPushButton("清除")
        clear_send_btn.clicked.connect(self.clear_send)
        self.auto_send_check = QCheckBox("定时发送")
        self.auto_send_check.stateChanged.connect(self.toggle_auto_send)
        self.auto_interval_edit = QLineEdit("1000")
        self.auto_interval_edit.setFixedWidth(64)
        send_ctrl.addWidget(send_btn)
        send_ctrl.addWidget(self.hex_send_check)
        send_ctrl.addWidget(self.append_newline_check)
        send_ctrl.addWidget(clear_send_btn)
        send_ctrl.addWidget(self.auto_send_check)
        send_ctrl.addWidget(self.auto_interval_edit)
        send_ctrl.addWidget(QLabel("ms"))
        send_ctrl.addStretch(1)
        send_layout.addLayout(send_ctrl)

        layout.addWidget(send_group)
        return box

    def _build_burn_panel(self):
        box = QGroupBox("文件烧录 (XMODEM)")
        layout = QVBoxLayout(box)

        file_row = QHBoxLayout()
        browse_btn = QPushButton("Browse")
        browse_btn.clicked.connect(self.browse_file)
        self.file_edit = QLineEdit()
        file_row.addWidget(browse_btn)
        file_row.addWidget(self.file_edit, stretch=1)
        layout.addLayout(file_row)

        preview_row = QHBoxLayout()
        preview_row.addWidget(QLabel("预览选择:"))
        self.firmware_combo = QComboBox()
        self.firmware_combo.setMaximumWidth(860)
        delete_btn = QPushButton("删除")
        use_btn = QPushButton("使用")
        delete_btn.clicked.connect(self.delete_preview_file)
        use_btn.clicked.connect(self.apply_preview_file)
        preview_row.addWidget(self.firmware_combo, stretch=1)
        preview_row.addWidget(delete_btn)
        preview_row.addWidget(use_btn)
        layout.addLayout(preview_row)

        addr_row = QHBoxLayout()
        addr_row.addWidget(QLabel("address:"))
        self.addr_edit = QLineEdit("0x8000000")
        self.addr_edit.setFixedWidth(160)
        addr_row.addWidget(self.addr_edit)
        addr_row.addWidget(QLabel("erase_length:"))
        self.erase_len_edit = QLineEdit("0x377000")
        self.erase_len_edit.setFixedWidth(160)
        addr_row.addWidget(self.erase_len_edit)
        addr_row.addStretch(1)
        layout.addLayout(addr_row)

        progress_row = QHBoxLayout()
        self.progress = QProgressBar()
        self.progress.setRange(0, 100)
        self.progress.setValue(0)
        self.progress.setTextVisible(True)
        self.progress.setFormat("0%")
        self.progress.setFixedHeight(24)
        self.progress.setStyleSheet(
            "QProgressBar { border: 1px solid #bfc9d1; border-radius: 4px; background: #eef2f6; text-align: center; }"
            "QProgressBar::chunk { background-color: #2ecc71; border-radius: 3px; }"
        )
        progress_row.addWidget(self.progress, stretch=1)
        layout.addLayout(progress_row)

        btn_row = QHBoxLayout()
        btn_row.setContentsMargins(0, 0, 0, 0)
        btn_row.setSpacing(8)
        self.start_btn = QPushButton("开  始")
        self.stop_btn = QPushButton("停  止")
        self.start_btn.setFixedHeight(36)
        self.stop_btn.setFixedHeight(36)
        self.start_btn.setStyleSheet(
            "QPushButton { background: #27ae60; color: white; font-size: 14px; font-weight: bold;"
            " border-radius: 5px; padding: 0 16px; }"
            "QPushButton:hover { background: #2ecc71; }"
            "QPushButton:disabled { background: #95a5a6; color: #d0d0d0; }"
        )
        self.stop_btn.setStyleSheet(
            "QPushButton { background: #e74c3c; color: white; font-size: 14px; font-weight: bold;"
            " border-radius: 5px; padding: 0 16px; }"
            "QPushButton:hover { background: #c0392b; }"
            "QPushButton:disabled { background: #95a5a6; color: #d0d0d0; }"
        )
        self.stop_btn.setEnabled(False)  # 初始状态停止不可点
        self.start_btn.clicked.connect(self.start_burn)
        self.stop_btn.clicked.connect(self.stop_burn)
        btn_row.addWidget(self.start_btn)
        btn_row.addWidget(self.stop_btn)
        btn_row.addStretch(1)
        layout.addLayout(btn_row)

        return box

    def _set_status_color(self, opened):
        if opened:
            self.serial_status_label.setText("串口已打开")
            self.serial_status_label.setStyleSheet(
                "font-size: 14px; font-weight: bold; color: #1a6b2e; "
                "background: #eafaf1; border: 2px solid #27ae60; border-radius: 4px; padding: 2px;"
            )
        else:
            self.serial_status_label.setText("串口未打开")
            self.serial_status_label.setStyleSheet(
                "font-size: 14px; font-weight: bold; color: #c0392b; "
                "background: #fdf2f0; border: 2px solid #e74c3c; border-radius: 4px; padding: 2px;"
            )

    def _inc_count(self, counter_name, delta):
        try:
            current = getattr(self, counter_name, 0)
            setattr(self, counter_name, max(0, int(current) + int(delta)))
            self._sync_inline_counts()
        except Exception:
            pass

    def _sync_inline_counts(self):
        recv_val = str(getattr(self, "recv_count", 0))
        send_val = str(getattr(self, "send_count", 0))
        if hasattr(self, "inline_count_label"):
            self.inline_count_label.setText(f"收:{recv_val}  发:{send_val}")

    def _sanitize_log_text(self, text):
        if not text:
            return ""
        # Windows clipboard treats NUL as terminator; strip NUL and most control chars.
        out = []
        for ch in text:
            if ch in ("\n", "\r", "\t"):
                out.append(ch)
                continue
            code = ord(ch)
            if code == 0:
                continue
            if code < 32:
                continue
            out.append(ch)
        return "".join(out)

    def log(self, message):
        if message is None:
            return

        msg = str(message)
        self._append_realtime_log(self._sanitize_log_text(msg))
        msg_size = self._text_size_bytes(msg)

        with self._state_lock:
            while self._queued_log_bytes + msg_size > self.max_recv_log_bytes and not self.log_queue.empty():
                try:
                    dropped = self.log_queue.get_nowait()
                except queue.Empty:
                    break
                self._queued_log_bytes = max(0, self._queued_log_bytes - self._text_size_bytes(dropped))

            self.log_queue.put_nowait(msg)
            self._queued_log_bytes += msg_size

    def _flush_log_queue(self):
        with self._realtime_log_lock:
            realtime_error = self._realtime_log_error
            self._realtime_log_error = ""

        if realtime_error:
            if hasattr(self, "realtime_save_btn"):
                self.realtime_save_btn.blockSignals(True)
                self.realtime_save_btn.setChecked(False)
                self.realtime_save_btn.setText("保存到文件(实时追加)")
                self.realtime_save_btn.blockSignals(False)
            self.log(f"[WARN] 实时落盘写入失败，已自动停止: {realtime_error}\n")

        with self._state_lock:
            recv_delta = self._recv_count_pending
            self._recv_count_pending = 0
            disconnect_reason = self._pending_disconnect_reason
            self._pending_disconnect_reason = ""

        if recv_delta:
            self._inc_count("recv_count", recv_delta)

        # 用户选中日志（例如 Ctrl+A）时，暂停刷新，避免选区被实时日志改动打断
        if self.recv_text.textCursor().hasSelection():
            return

        max_batch = 200
        processed = 0
        chunks = []
        drained_bytes = 0
        while not self.log_queue.empty() and processed < max_batch:
            chunk = self.log_queue.get_nowait()
            chunks.append(chunk)
            drained_bytes += self._text_size_bytes(chunk)
            processed += 1

        if drained_bytes:
            with self._state_lock:
                self._queued_log_bytes = max(0, self._queued_log_bytes - drained_bytes)

        if chunks:
            self._append_log_text("".join(chunks))
            if self.auto_scroll_check.isChecked() and not self.recv_text.textCursor().hasSelection():
                self.recv_text.moveCursor(QTextCursor.End)

        if disconnect_reason and not self._disconnect_handled:
            self._disconnect_handled = True
            self.log(f"[WARN] {disconnect_reason}\n")
            # 烧录/BOOT流程中不要在UI线程强制关串口，避免把 self.ser 置空导致工作线程异常。
            if not self.burn_active.is_set() and not self.boot_active.is_set():
                self.close_serial()

    def save_recv_log(self):
        content = self._get_full_log_text().rstrip()
        if not content:
            QMessageBox.information(self, "提示", "当前没有可保存的日志")
            return

        default_name = f"fcm362k_log_{datetime.now().strftime('%Y%m%d_%H%M%S')}.txt"
        path, _ = QFileDialog.getSaveFileName(self, "保存日志", default_name, "Text Files (*.txt);;All Files (*.*)")
        if not path:
            return

        try:
            with open(path, "w", encoding="utf-8") as f:
                f.write(content)
            self.log(f"[INFO] 已保存缓冲区日志(<=5MB): {path}\n")
        except Exception as exc:
            QMessageBox.critical(self, "保存失败", str(exc))

    def _append_realtime_log(self, text):
        if not text:
            return

        with self._realtime_log_lock:
            if not self._realtime_log_enabled or not self._realtime_log_fp:
                return

            try:
                self._realtime_log_fp.write(text)
            except Exception as exc:
                try:
                    self._realtime_log_fp.close()
                except Exception:
                    pass
                self._realtime_log_fp = None
                self._realtime_log_enabled = False
                self._realtime_log_error = str(exc)

    def _stop_realtime_log_file(self, emit_notice=True):
        with self._realtime_log_lock:
            old_path = self._realtime_log_path
            fp = self._realtime_log_fp
            self._realtime_log_fp = None
            self._realtime_log_enabled = False

        if fp:
            try:
                fp.close()
            except Exception:
                pass

        if hasattr(self, "realtime_save_btn"):
            self.realtime_save_btn.blockSignals(True)
            self.realtime_save_btn.setChecked(False)
            self.realtime_save_btn.setText("保存到文件(实时追加)")
            self.realtime_save_btn.blockSignals(False)

        if emit_notice and old_path:
            self.log(f"[INFO] 已停止实时落盘: {old_path}\n")

    def toggle_realtime_log_file(self, checked):
        if checked:
            self._start_realtime_log_file()
        else:
            self._stop_realtime_log_file(emit_notice=True)

    def _start_realtime_log_file(self):
        default_name = f"fcm362k_realtime_{datetime.now().strftime('%Y%m%d_%H%M%S')}.txt"
        initial = self._realtime_log_path if self._realtime_log_path else default_name
        path, _ = QFileDialog.getSaveFileName(self, "实时日志输出文件", initial, "Text Files (*.txt);;All Files (*.*)")
        if not path:
            if hasattr(self, "realtime_save_btn"):
                self.realtime_save_btn.blockSignals(True)
                self.realtime_save_btn.setChecked(False)
                self.realtime_save_btn.blockSignals(False)
            return

        try:
            fp = open(path, "a", encoding="utf-8", buffering=1)
        except Exception as exc:
            QMessageBox.critical(self, "开启失败", f"实时落盘文件无法打开: {exc}")
            if hasattr(self, "realtime_save_btn"):
                self.realtime_save_btn.blockSignals(True)
                self.realtime_save_btn.setChecked(False)
                self.realtime_save_btn.blockSignals(False)
            return

        with self._realtime_log_lock:
            old_fp = self._realtime_log_fp
            self._realtime_log_fp = fp
            self._realtime_log_path = path
            self._realtime_log_enabled = True
            self._realtime_log_error = ""

        if old_fp:
            try:
                old_fp.close()
            except Exception:
                pass
        if hasattr(self, "realtime_save_btn"):
            self.realtime_save_btn.setText("停止保存到文件")
        self.log(f"[INFO] 已开启实时落盘: {path}\n")

    def copy_all_recv_log(self):
        content = self._get_full_log_text()
        if not content:
            return
        QApplication.clipboard().setText(content)

    def _append_log_text(self, msg):
        msg = self._sanitize_log_text(msg)
        parts = msg.splitlines(keepends=True)
        if not parts:
            return

        # 使用独立光标写入，避免覆盖用户当前选区（例如 Ctrl+A 后复制）
        cursor = QTextCursor(self.recv_text.document())
        cursor.movePosition(QTextCursor.End)
        rendered_parts = []

        for part in parts:
            prefix = ""
            if self.log_ts_check.isChecked() and self._log_at_line_start:
                ts = datetime.now().strftime("%H:%M:%S.%f")[:-3]
                prefix = f"[{ts}] "
                cursor.insertText(prefix)

            fmt = QTextCharFormat()
            if "[ERROR]" in part or "[WARN]" in part:
                fmt.setForeground(QColor("#c0392b"))

            cursor.insertText(part, fmt)
            rendered_parts.append(prefix + part)
            self._log_at_line_start = part.endswith("\n")

        if rendered_parts:
            rendered_chunk = "".join(rendered_parts)
            self._full_log_parts.append(rendered_chunk)
            self._full_log_bytes += self._text_size_bytes(rendered_chunk)
            self._trim_full_log_cache()
            self._trim_recv_document()

        # 仅在无选区时同步到末尾，避免打断用户复制操作
        if not self.recv_text.textCursor().hasSelection():
            self.recv_text.setTextCursor(cursor)

    def detect_ports(self):
        ports = []
        for p in list_ports.comports():
            label = p.device
            if p.description:
                label = f"{p.device} - {p.description}"
            ports.append((p.device, label))

        self._port_map = {item[1]: item[0] for item in ports}
        self.port_combo.clear()
        for _, label in ports:
            self.port_combo.addItem(label)

        if ports:
            self.port_combo.setCurrentIndex(0)
            self.log("[INFO] 串口检测完成\n")
        else:
            self.log("[WARN] 未检测到串口\n")

    def _get_port_device(self):
        text = self.port_combo.currentText().strip()
        if hasattr(self, "_port_map") and text in self._port_map:
            return self._port_map[text]
        return text.split(" - ")[0] if text else ""

    def _apply_dtr_rts_safe_on_open(self):
        if not self.ser or not self.ser.is_open:
            return

        try:
            self.ser.setDTR(False)
            self.ser.setRTS(False)
            self.log("[INFO] 已应用控制线安全态: DTR=0 RTS=0\n")
        except Exception as exc:
            self.log(f"[WARN] 应用控制线安全态失败: {exc}\n")

    def open_serial(self):
        if self.ser and self.ser.is_open:
            return

        port = self._get_port_device()
        if not port:
            QMessageBox.critical(self, "错误", "请先选择串口")
            return

        try:
            baud = int(self.baud_combo.currentText().strip())
            data_bits = int(self.data_bits_combo.currentText().strip())
            parity = self.parity_combo.currentText().strip().upper()
            stop_bits_text = self.stop_bits_combo.currentText().strip()

            stop_map = {"1": serial.STOPBITS_ONE, "1.5": serial.STOPBITS_ONE_POINT_FIVE, "2": serial.STOPBITS_TWO}
            bytesize_map = {5: serial.FIVEBITS, 6: serial.SIXBITS, 7: serial.SEVENBITS, 8: serial.EIGHTBITS}
            parity_map = {"N": serial.PARITY_NONE, "E": serial.PARITY_EVEN, "O": serial.PARITY_ODD}

            self.ser = serial.Serial(
                port=port,
                baudrate=baud,
                bytesize=bytesize_map[data_bits],
                parity=parity_map[parity],
                stopbits=stop_map[stop_bits_text],
                timeout=0.2,
                xonxoff=False,
                rtscts=False,
            )
        except Exception as exc:
            QMessageBox.critical(self, "打开失败", str(exc))
            self.ser = None
            return

        self._disconnect_handled = False
        self.serial_status_label.setText("串口已打开")
        self._set_status_color(True)
        self.open_btn.setEnabled(False)
        self.close_btn.setEnabled(True)
        self.log(f"[INFO] 串口已打开: {port}\n")
        self._apply_dtr_rts_safe_on_open()
        self._start_reader()

    def close_serial(self):
        self.boot_stop.set()
        if self.boot_thread and self.boot_thread.is_alive():
            self.boot_thread.join(timeout=1.0)
        self.boot_thread = None

        self.reader_stop.set()
        if self.reader_thread and self.reader_thread.is_alive():
            self.reader_thread.join(timeout=1.0)
        self.reader_thread = None

        if self.ser:
            try:
                self.ser.close()
            except Exception:
                pass
        self.ser = None
        self._disconnect_handled = False
        self._set_status_color(False)
        self.open_btn.setEnabled(True)
        self.close_btn.setEnabled(False)
        self.log("[INFO] 串口已关闭\n")

    def _handle_serial_disconnect(self, reason=""):
        if self._disconnect_handled:
            return
        with self._state_lock:
            if reason:
                self._pending_disconnect_reason = reason
            elif not self._pending_disconnect_reason:
                self._pending_disconnect_reason = "串口连接已断开"

    def enter_boot_mode(self):
        if not self.ser or not self.ser.is_open:
            QMessageBox.critical(self, "错误", "请先打开串口")
            return

        if self.burn_active.is_set():
            QMessageBox.warning(self, "提示", "烧录进行中，请稍后再尝试")
            return

        if self.boot_thread and self.boot_thread.is_alive():
            QMessageBox.warning(self, "提示", "BOOT触发正在进行中")
            return

        self.boot_stop.clear()
        self.boot_thread = threading.Thread(target=self._boot_pulse_worker, daemon=True)
        self.boot_thread.start()

    def _boot_pulse_worker(self):
        if not self.ser or not self.ser.is_open:
            return

        self.boot_active.set()
        self.log("[INFO] 正在尝试 reboot 进入BOOT...\n")
        try:
            probe = self._read_serial_for(0.25).lower()
            if b"boot >" in probe or b"boot abort" in probe or b"receiving xmodem" in probe:
                self.log("[INFO] 设备已在BOOT模式，无需重复触发\n")
                return

            try:
                self.ser.write(b"reboot\r\n")
                self.log("[INFO] 已发送 reboot 命令\n")
            except Exception as exc:
                self.log(f"[WARN] 发送 reboot 失败: {exc}\n")
                return

            recv = b""
            start = time.time()
            deadline = start + 6.0
            reboot_markers = (b"mcu mode", b"count=", b"rstcause", b"bootrom")
            boot_markers = (b"boot >", b"boot abort", b"receiving xmodem")
            reboot_seen = False
            manual_hint_shown = False

            while time.time() < deadline and not self.boot_stop.is_set():
                if not self.ser or not self.ser.is_open:
                    break

                chunk = self.ser.read(self.ser.in_waiting or 1)
                if chunk:
                    recv += chunk
                    self.log(chunk.decode(errors="replace"))
                    low = recv.lower()

                    if any(marker in low for marker in boot_markers):
                        break

                    if not manual_hint_shown and b"unknown command" in low:
                        manual_hint_shown = True
                        self.log("[WARN] reboot 不支持，切换为手动复位+0x0A模式\n")
                        self.log("[INFO] 请在6秒内手动按复位键...\n")

                    if any(marker in low for marker in reboot_markers):
                        reboot_seen = True

                if not manual_hint_shown and not reboot_seen and time.time() - start > 1.0:
                    manual_hint_shown = True
                    self.log("[WARN] reboot 超时无响应，切换为手动复位+0x0A模式\n")
                    self.log("[INFO] 请在6秒内手动按复位键...\n")

                try:
                    self.ser.write(b"\x0A")
                except Exception:
                    break
                time.sleep(0.02)

            low = recv.lower()
            if b"boot >" in low or b"boot abort" in low or b"receiving xmodem" in low:
                self.log("[INFO] 已检测到BOOT提示，停止触发发送\n")
            else:
                self.log("[WARN] 未进入BOOT，请重试\n")

            self.log("[INFO] BOOT触发发送结束\n")
        except Exception as exc:
            self.log(f"[WARN] BOOT触发发送失败: {exc}\n")
        finally:
            self.boot_active.clear()

    def _start_reader(self):
        if self.reader_thread and self.reader_thread.is_alive():
            return
        self.reader_stop.clear()
        self.reader_thread = threading.Thread(target=self._reader_loop, daemon=True)
        self.reader_thread.start()

    def _pause_reader(self):
        self.reader_stop.set()
        if self.reader_thread and self.reader_thread.is_alive():
            self.reader_thread.join(timeout=1.0)
        self.reader_thread = None

    def _resume_reader_if_needed(self):
        if self.ser and self.ser.is_open and not self.boot_active.is_set() and not self.burn_active.is_set():
            self._start_reader()

    def _reader_loop(self):
        while not self.reader_stop.is_set():
            if not self.ser or not self.ser.is_open:
                if self.ser and not self._disconnect_handled:
                    self._handle_serial_disconnect("串口连接已断开")
                break

            if self.burn_active.is_set():
                time.sleep(0.05)
                continue
            if self.boot_active.is_set():
                time.sleep(0.02)
                continue
            try:
                data = self.ser.read(self.ser.in_waiting or 1)
            except Exception as exc:
                self._handle_serial_disconnect(f"串口异常断开: {exc}")
                break
            if not data:
                continue

            with self._state_lock:
                self._recv_count_pending += len(data)
            if self.hex_recv_check.isChecked():
                text = data.hex(" ").upper() + "\n"
            else:
                text = data.decode(errors="replace")
            self.log(text)

    def clear_recv(self):
        self.recv_text.clear()
        self._full_log_parts.clear()
        self._full_log_bytes = 0
        self._log_at_line_start = True
        # 清除搜索状态
        self.recv_text.setExtraSelections([])
        self._search_cursors = []
        self._search_extra_selections = []
        self._search_index = -1
        self._search_prev_index = -1
        self.search_count_label.setText("0 / 0")

    def _get_full_log_text(self):
        if not self._full_log_parts:
            return ""
        return self._sanitize_log_text("".join(self._full_log_parts))

    def clear_send(self):
        self.send_text.clear()

    def clear_serial_counts(self):
        self.recv_count = 0
        self.send_count = 0
        self._sync_inline_counts()
        self.log("[INFO] 串口计数已清空\n")

    def search_keyword(self):
        keyword = self.search_combo.currentText()
        if not keyword:
            self.search_count_label.setText("0 / 0")
            self.recv_text.setExtraSelections([])
            self._search_cursors = []
            self._search_extra_selections = []
            return

        # 历史记录：将当前关键词移到顶部，最多保留 20 条
        existing = [self.search_combo.itemText(i) for i in range(self.search_combo.count())]
        if keyword in existing:
            self.search_combo.removeItem(existing.index(keyword))
        self.search_combo.insertItem(0, keyword)
        if self.search_combo.count() > 20:
            self.search_combo.removeItem(self.search_combo.count() - 1)
        self.search_combo.setCurrentIndex(0)

        self._search_current_keyword = keyword
        self._search_cursors = []
        self._search_extra_selections = []
        self._search_index = -1
        self._search_prev_index = -1

        doc = self.recv_text.document()
        cursor = QTextCursor(doc)
        cursor.movePosition(QTextCursor.Start)

        yellow_fmt = QTextCharFormat()
        yellow_fmt.setBackground(QColor(255, 230, 0))
        yellow_fmt.setForeground(QColor(0, 0, 0))

        while True:
            if self.search_case_check.isChecked():
                cursor = doc.find(keyword, cursor, QTextDocument.FindCaseSensitively)
            else:
                cursor = doc.find(keyword, cursor)
            if cursor.isNull():
                break

            sel = QTextEdit.ExtraSelection()
            sel.format = yellow_fmt
            sel.cursor = QTextCursor(cursor)
            self._search_extra_selections.append(sel)
            self._search_cursors.append((cursor.selectionStart(), cursor.selectionEnd()))

        self.recv_text.setExtraSelections(self._search_extra_selections)

        count = len(self._search_cursors)
        if count > 0:
            self._search_index = 0
            self._jump_to_search_index()
        else:
            self.search_count_label.setText("0 / 0")

    def _jump_to_search_index(self):
        if not self._search_cursors or self._search_index < 0:
            return
        count = len(self._search_cursors)
        self.search_count_label.setText(f"{self._search_index + 1} / {count}")

        doc = self.recv_text.document()
        yellow_fmt = QTextCharFormat()
        yellow_fmt.setBackground(QColor(255, 230, 0))
        yellow_fmt.setForeground(QColor(0, 0, 0))
        orange_fmt = QTextCharFormat()
        orange_fmt.setBackground(QColor(255, 100, 0))
        orange_fmt.setForeground(QColor(255, 255, 255))

        # 重建所有 ExtraSelections：当前项橙色，其余黄色
        updated = []
        for i, (s, e) in enumerate(self._search_cursors):
            cur = QTextCursor(doc)
            cur.setPosition(s)
            cur.setPosition(e, QTextCursor.KeepAnchor)
            sel = QTextEdit.ExtraSelection()
            sel.format = orange_fmt if i == self._search_index else yellow_fmt
            sel.cursor = cur
            updated.append(sel)

        self.recv_text.setExtraSelections(updated)

        # 滚动到当前匹配项
        cs, _ = self._search_cursors[self._search_index]
        jump_cur = QTextCursor(doc)
        jump_cur.setPosition(cs)
        self.recv_text.setTextCursor(jump_cur)
        self.recv_text.ensureCursorVisible()

    def search_next(self):
        if not self._search_cursors:
            self.search_keyword()
            return
        self._search_index = (self._search_index + 1) % len(self._search_cursors)
        self._jump_to_search_index()

    def search_prev(self):
        if not self._search_cursors:
            self.search_keyword()
            return
        self._search_index = (self._search_index - 1) % len(self._search_cursors)
        self._jump_to_search_index()

    def clear_search_highlight(self):
        self.recv_text.setExtraSelections([])
        self.search_combo.setCurrentText("")
        self.search_count_label.setText("0 / 0")
        self._search_current_keyword = ""
        self._search_cursors = []
        self._search_extra_selections = []
        self._search_index = -1
        self._search_prev_index = -1

    def load_common_command(self):
        cmd = self.common_cmd_combo.currentText().strip()
        if not cmd or cmd == "-- 请选择 --":
            return
        self.send_text.setPlainText(cmd)

    def send_common_command(self):
        cmd = self.common_cmd_combo.currentText().strip()
        if not cmd or cmd == "-- 请选择 --":
            return
        self.send_text.setPlainText(cmd)
        self.send_once()

    def _parse_send_data(self):
        raw = self.send_text.toPlainText().strip()
        if not raw:
            return b""

        if self.hex_send_check.isChecked():
            cleaned = raw.replace("\n", " ").replace("\r", " ").strip()
            if not cleaned:
                return b""
            return bytes.fromhex(cleaned)

        lowered = raw.lower()
        if lowered in ("0a", "0x0a", "\\x0a"):
            return b"\x0A"

        payload = raw.encode()
        if self.append_newline_check.isChecked() and not raw.endswith(("\r", "\n")):
            payload += b"\r\n"
        return payload

    def send_once(self):
        if not self.ser or not self.ser.is_open:
            QMessageBox.critical(self, "错误", "请先打开串口")
            return

        if self.burn_active.is_set():
            QMessageBox.warning(self, "提示", "烧录进行中，暂不支持手动发送")
            return

        try:
            payload = self._parse_send_data()
        except Exception as exc:
            QMessageBox.critical(self, "发送失败", f"数据格式错误: {exc}")
            return

        if not payload:
            return

        try:
            self.ser.write(payload)
            self._inc_count("send_count", len(payload))
            # 自动保存发送的命令到常用命令
            cmd_text = self.send_text.toPlainText().strip()
            if cmd_text:
                self._add_recent_command(cmd_text)
        except Exception as exc:
            QMessageBox.critical(self, "发送失败", str(exc))

    def toggle_auto_send(self):
        if self.auto_send_check.isChecked():
            try:
                interval = int(self.auto_interval_edit.text().strip())
                if interval < 10:
                    interval = 10
            except ValueError:
                interval = 1000
            self.auto_send_timer.start(interval)
        else:
            self.auto_send_timer.stop()

    def _auto_send_tick(self):
        try:
            self.send_once()
        except Exception:
            pass

    def browse_file(self):
        initial_dir = ""
        current_file = self.file_edit.text().strip()
        if current_file and os.path.isfile(current_file):
            initial_dir = os.path.dirname(current_file)
        elif self.recent_files:
            initial_dir = os.path.dirname(self.recent_files[0])

        path, _ = QFileDialog.getOpenFileName(self, "选择固件文件", initial_dir, "BIN Files (*.bin);;All Files (*.*)")
        if path:
            self._on_firmware_selected(path)

    def apply_preview_file(self):
        key = self.firmware_combo.currentText().strip()
        if not key:
            return
        path = self._firmware_preview_map.get(key)
        if path and os.path.isfile(path):
            self._on_firmware_selected(path)

    def delete_preview_file(self):
        key = self.firmware_combo.currentText().strip()
        if not key:
            return

        path = self._firmware_preview_map.get(key)
        if not path:
            return

        norm = os.path.normpath(path)
        self.recent_files = [p for p in self.recent_files if os.path.normpath(p) != norm]
        self._save_recent_files()

        if norm not in self.deleted_preview_files:
            self.deleted_preview_files.insert(0, norm)
            self.deleted_preview_files = self.deleted_preview_files[:200]
            self._save_deleted_preview_files()

        current_file = os.path.normpath(self.file_edit.text().strip()) if self.file_edit.text().strip() else ""
        if current_file == norm:
            self.file_edit.clear()

        self.refresh_firmware_preview()
        self.log(f"[INFO] 已从预览列表移除: {os.path.basename(path)}\n")

    def refresh_firmware_preview(self):
        current_file = self.file_edit.text().strip()

        candidates = []
        seen = set()
        deleted = {os.path.normpath(p) for p in self.deleted_preview_files}

        if current_file and os.path.isfile(current_file):
            norm = os.path.normpath(current_file)
            if norm not in deleted:
                seen.add(norm)
                candidates.append(current_file)

        for path in self.recent_files:
            if os.path.isfile(path):
                norm = os.path.normpath(path)
                if norm not in seen and norm not in deleted:
                    seen.add(norm)
                    candidates.append(path)

        candidates.sort(key=lambda p: os.path.getmtime(p), reverse=True)
        self._firmware_preview_map = {}
        self.firmware_combo.clear()
        for path in candidates[:20]:
            display = self._format_firmware_display(path)
            self._firmware_preview_map[display] = path
            self.firmware_combo.addItem(display)

    def _format_firmware_display(self, path):
        name = os.path.basename(path)
        try:
            size = os.path.getsize(path)
            mtime = time.strftime("%m-%d %H:%M", time.localtime(os.path.getmtime(path)))
            return f"{name} | {size / (1024 * 1024):.2f}MB | {mtime}"
        except Exception:
            return name

    def _on_firmware_selected(self, path):
        self.file_edit.setText(path)
        norm = os.path.normpath(path)
        if norm in self.deleted_preview_files:
            self.deleted_preview_files = [p for p in self.deleted_preview_files if os.path.normpath(p) != norm]
            self._save_deleted_preview_files()
        self._add_recent_file(path)
        self.refresh_firmware_preview()

    def _add_recent_file(self, path):
        if not path:
            return
        path = os.path.normpath(path)
        if path in self.recent_files:
            self.recent_files.remove(path)
        self.recent_files.insert(0, path)
        self.recent_files = [p for p in self.recent_files if os.path.isfile(p)][:20]
        self._save_recent_files()

    def _recent_file_store_path(self):
        return os.path.join(os.path.expanduser("~"), ".fcm362k_recent_files.json")

    def _load_recent_files(self):
        path = self._recent_file_store_path()
        try:
            if os.path.isfile(path):
                with open(path, "r", encoding="utf-8") as f:
                    data = json.load(f)
                if isinstance(data, list):
                    self.recent_files = [
                        os.path.normpath(p) for p in data if isinstance(p, str) and os.path.isfile(p)
                    ][:20]
        except Exception:
            self.recent_files = []

    def _save_recent_files(self):
        path = self._recent_file_store_path()
        try:
            with open(path, "w", encoding="utf-8") as f:
                json.dump(self.recent_files, f, ensure_ascii=False, indent=2)
        except Exception:
            pass

    def _deleted_preview_store_path(self):
        return os.path.join(os.path.expanduser("~"), ".fcm362k_deleted_preview_files.json")

    def _load_deleted_preview_files(self):
        path = self._deleted_preview_store_path()
        try:
            if os.path.isfile(path):
                with open(path, "r", encoding="utf-8") as f:
                    data = json.load(f)
                if isinstance(data, list):
                    self.deleted_preview_files = [os.path.normpath(p) for p in data if isinstance(p, str)][:200]
        except Exception:
            self.deleted_preview_files = []

    def _save_deleted_preview_files(self):
        path = self._deleted_preview_store_path()
        try:
            with open(path, "w", encoding="utf-8") as f:
                json.dump(self.deleted_preview_files, f, ensure_ascii=False, indent=2)
        except Exception:
            pass

    def _recent_commands_store_path(self):
        return os.path.join(os.path.expanduser("~"), ".fcm362k_recent_commands.json")

    def _load_recent_commands(self):
        path = self._recent_commands_store_path()
        try:
            if os.path.isfile(path):
                with open(path, "r", encoding="utf-8") as f:
                    data = json.load(f)
                if isinstance(data, list):
                    self.recent_commands = [cmd for cmd in data if isinstance(cmd, str)][:20]
                    self._refresh_common_cmd_combo()
        except Exception:
            self.recent_commands = []

    def _save_recent_commands(self):
        path = self._recent_commands_store_path()
        try:
            with open(path, "w", encoding="utf-8") as f:
                json.dump(self.recent_commands, f, ensure_ascii=False, indent=2)
        except Exception:
            pass

    def _add_recent_command(self, cmd):
        """添加命令到最近使用，去重，最多保留20个"""
        if not cmd or cmd == "-- 请选择 --":
            return
        
        # 如果已存在，删除它（让最新的排在前面）
        if cmd in self.recent_commands:
            self.recent_commands.remove(cmd)
        
        # 添加到开头
        self.recent_commands.insert(0, cmd)
        
        # 只保留20个
        self.recent_commands = self.recent_commands[:20]
        
        # 保存到文件
        self._save_recent_commands()
        
        # 刷新UI
        self._refresh_common_cmd_combo()

    def _refresh_common_cmd_combo(self):
        """刷新常用命令下拉框"""
        current_text = self.common_cmd_combo.currentText()
        self.common_cmd_combo.blockSignals(True)
        self.common_cmd_combo.clear()
        
        # 添加固定命令
        items = ["-- 请选择 --", "reboot", "help", "f 1 3 1 2 1", "f 3", "x 8000000 377000", "g 8000000"]
        
        # 添加最近使用的命令
        if self.recent_commands:
            items.append("--- 最近使用 ---")
            items.extend(self.recent_commands)
        
        self.common_cmd_combo.addItems(items)
        self.common_cmd_combo.blockSignals(False)
        
        # 恢复之前的选择
        idx = self.common_cmd_combo.findText(current_text)
        if idx >= 0:
            self.common_cmd_combo.setCurrentIndex(idx)

    def delete_common_command(self):
        """删除选中的常用命令"""
        cmd = self.common_cmd_combo.currentText().strip()
        if not cmd or cmd.startswith("--"):
            QMessageBox.warning(self, "提示", "无法删除固定命令")
            return
        
        if cmd in self.recent_commands:
            self.recent_commands.remove(cmd)
            self._save_recent_commands()
            self._refresh_common_cmd_combo()
            self.log(f"[INFO] 已删除命令: {cmd}\n")

    def _parse_int(self, text):
        return int(text.strip(), 0)

    def start_burn(self):
        if self.burn_thread and self.burn_thread.is_alive():
            QMessageBox.warning(self, "提示", "烧录正在进行中")
            return

        if not self.ser or not self.ser.is_open:
            QMessageBox.critical(self, "错误", "请先打开串口")
            return

        file_path = self.file_edit.text().strip()
        if not file_path or not os.path.isfile(file_path):
            QMessageBox.critical(self, "错误", "请选择有效的固件文件")
            return
        self._add_recent_file(file_path)

        try:
            start_addr = self._parse_int(self.addr_edit.text())
            erase_len = self._parse_int(self.erase_len_edit.text())
        except Exception:
            QMessageBox.critical(self, "错误", "地址或擦除长度格式错误，支持十六进制(0x)或十进制")
            return

        self._stop_auto_send_if_needed()

        self.burn_stop.clear()
        self.progress.setValue(0)
        self.progress.setFormat("0%")
        self.start_btn.setEnabled(False)
        self.stop_btn.setEnabled(True)

        self.burn_thread = threading.Thread(
            target=self._burn_worker,
            args=(file_path, start_addr, erase_len),
            daemon=True,
        )
        self.burn_thread.start()

    def stop_burn(self):
        self.burn_stop.set()
        if self.ser and self.ser.is_open:
            try:
                self.ser.write(b"\x18\x18\x18")
            except Exception:
                pass
        self.log("\n[WARN] 用户请求停止烧录\n")
        self.start_btn.setEnabled(True)
        self.stop_btn.setEnabled(False)

    def _stop_auto_send_if_needed(self):
        if self.auto_send_check.isChecked():
            self.auto_send_check.setChecked(False)
        self.auto_send_timer.stop()

    def _burn_worker(self, file_path, start_addr, erase_len):
        self.burn_active.set()
        self._queued_run_cmd = False
        self._xmodem_prefetched = b""
        prev_timeout = None
        try:
            self._pause_reader()
            if self.ser and self.ser.is_open:
                prev_timeout = self.ser.timeout
                self.ser.timeout = 1.0

            with open(file_path, "rb") as stream:
                self.total_bytes = os.path.getsize(file_path)
                self.sent_bytes = 0

                if not self._wait_for_xmodem_ready(start_addr, erase_len):
                    self.log("[ERROR] 设备未进入XMODEM接收状态\n")
                    return

                modem = XMODEM(self._x_getc, self._x_putc)
                self.log("[INFO] 开始XMODEM发送...\n")
                ok = modem.send(stream, retry=16, timeout=8)

                if not ok or self.burn_stop.is_set():
                    self.log("[ERROR] 发送失败或被中断\n")
                    return

                self._set_progress(100)
                self.log("[INFO] XMODEM发送完成\n")
                self._run_firmware_after_burn()
        except Exception as exc:
            self.log(f"[ERROR] 烧录异常: {exc}\n")
        finally:
            try:
                if self.ser and self.ser.is_open and prev_timeout is not None:
                    self.ser.timeout = prev_timeout
            except Exception:
                pass
            self.burn_active.clear()
            self._resume_reader_if_needed()
            self.burn_finished_signal.emit()

    def _on_burn_finished(self):
        self.burn_thread = None
        self.start_btn.setEnabled(True)
        self.stop_btn.setEnabled(False)

    def _prepare_boot_flash_config(self):
        if not self.ser or not self.ser.is_open:
            return False

        for cfg_cmd in ("f 1 3 1 2 1", "f 3"):
            try:
                self.ser.write((cfg_cmd + "\r\n").encode())
            except Exception:
                return False
            self.log(f"[INFO] 已发送配置命令: {cfg_cmd}\n")
            feedback = self._read_serial_for(0.5).lower()
            if b"unknown command" in feedback:
                self.log(f"[WARN] 配置命令未被确认: {cfg_cmd}\n")
                return False

        return True

    def _wait_for_xmodem_ready(self, start_addr, erase_len):
        if not self.ser or not self.ser.is_open:
            return False

        cmd = f"x {start_addr:X} {erase_len:X}\r\n".encode()
        run_cmd_text = f"g {start_addr:X}"
        run_cmd = (run_cmd_text + "\r\n").encode()
        recv = b""
        retry = 150
        manual_reset_hint_shown = False
        manual_reset_deadline = 0.0
        last_manual_retry = 0.0
        boot_cfg_applied = False
        reboot_sent = False
        boot_seen = False
        xmodem_banner_seen = False
        last_x_sent = 0.0
        run_cmd_queued = False

        try:
            self.ser.reset_input_buffer()
        except Exception:
            pass

        probe = self._read_serial_for(0.15).lower()
        if b"boot >" in probe or b"bootrom" in probe or b"mcu mode" in probe:
            boot_seen = True
            boot_cfg_applied = self._prepare_boot_flash_config()
            self.ser.write(cmd)
            if not run_cmd_queued:
                self.ser.write(run_cmd)
                run_cmd_queued = True
                self.log(f"[INFO] 已预置运行命令: {run_cmd_text}\n")
            last_x_sent = time.time()
            self.log("[INFO] 已发送握手命令，等待设备进入XMODEM...\n")
        else:
            try:
                self.ser.write(b"reboot\r\n")
                reboot_sent = True
                self.log("[INFO] 检测到应用态命令行，先发送 reboot，等待进入BOOT后再握手\n")
            except Exception as exc:
                self.log(f"[WARN] 发送 reboot 失败: {exc}\n")
                return False

        while retry > 0:
            if self.burn_stop.is_set():
                return False

            if not self.ser or not self.ser.is_open:
                self.log("[ERROR] 串口已断开，烧录终止\n")
                return False

            try:
                chunk = self.ser.read(self.ser.in_waiting or 1)
            except Exception as exc:
                self.log(f"[ERROR] 串口读取失败，烧录终止: {exc}\n")
                return False
            if chunk:
                recv += chunk
                text = chunk.decode(errors="replace")
                self.log(text)
                low = recv.lower()
                low_chunk = chunk.lower()

                if b"receiving xmodem" in low_chunk or (b"xmodem" in low_chunk and b"data to" in low_chunk):
                    xmodem_banner_seen = True

                if xmodem_banner_seen and (b"c" in low_chunk or b"\x15" in chunk):
                    self._xmodem_prefetched = b"\x15" if b"\x15" in chunk else b"C"
                    self._queued_run_cmd = run_cmd_queued
                    self.log("[INFO] 设备已进入XMODEM接收状态\n")
                    return True

                if not manual_reset_hint_shown and b"unknown command 'x'" in low:
                    manual_reset_hint_shown = True
                    manual_reset_deadline = time.time() + 6.0
                    self.log("[WARN] 当前固件不支持 reboot/x 指令，请在6秒内硬件重启进入BOOT\n")
                    self.log("[INFO] 在XMODEM超时前完成硬件重启即可继续烧录\n")

                if (b"bootrom" in low or b"mcu mode" in low or b"count=" in low) and not xmodem_banner_seen:
                    boot_seen = True
                    if not boot_cfg_applied:
                        boot_cfg_applied = self._prepare_boot_flash_config()
                    self.ser.write(cmd)
                    if not run_cmd_queued:
                        self.ser.write(run_cmd)
                        run_cmd_queued = True
                        self.log(f"[INFO] 已预置运行命令: {run_cmd_text}\n")
                    last_x_sent = time.time()
                    recv = b""
                    retry = 150
                    self.log("[INFO] 检测到BOOT日志，重新发送握手命令\n")
                    time.sleep(0.1)
                    continue

                if b"boot >" in low and not boot_cfg_applied and not xmodem_banner_seen:
                    boot_seen = True
                    boot_cfg_applied = self._prepare_boot_flash_config()
                    self.ser.write(cmd)
                    if not run_cmd_queued:
                        self.ser.write(run_cmd)
                        run_cmd_queued = True
                        self.log(f"[INFO] 已预置运行命令: {run_cmd_text}\n")
                    last_x_sent = time.time()
                    recv = b""
                    retry = 150
                    self.log("[INFO] 检测到BOOT提示，立即发送握手命令\n")
                    time.sleep(0.05)
                    continue

            low = recv.lower()
            if b"receiving xmodem" in low:
                xmodem_banner_seen = True
                self._queued_run_cmd = run_cmd_queued
                self.log("[INFO] 设备已进入XMODEM接收状态\n")
                return True

            if b"\r\naic>" in recv and b"reboot\r\n\r\naic>" not in recv:
                if not reboot_sent:
                    self.ser.write(b"reboot\r\n")
                    reboot_sent = True
                recv = b""
                retry = 150
                self.log("[INFO] 检测到普通命令行，发送 reboot，等待BOOT后再发握手\n")
                time.sleep(0.1)
                continue

            if b"xyzmodem - crc mode" in low and b"0 (0x00000000) bytes received" in low:
                self.log("[WARN] 检测到残留XMODEM会话，尝试终止后重试\n")
                self._stop_last_transmission()
                self.ser.write(cmd)
                if not run_cmd_queued and boot_seen:
                    self.ser.write(run_cmd)
                    run_cmd_queued = True
                    self.log(f"[INFO] 已预置运行命令: {run_cmd_text}\n")
                last_x_sent = time.time()
                recv = b""
                retry = 150
                self.log("[INFO] 已重新发送握手命令\n")
                time.sleep(0.1)
                continue

            if b"Mcu mode\r\ncount=4" in recv:
                boot_seen = True
                self.ser.write(cmd)
                if not run_cmd_queued:
                    self.ser.write(run_cmd)
                    run_cmd_queued = True
                    self.log(f"[INFO] 已预置运行命令: {run_cmd_text}\n")
                last_x_sent = time.time()
                recv = b""
                retry = 150
                self.log("[INFO] 重新发送握手命令\n")
                time.sleep(0.1)
                continue

            retry -= 1
            if retry <= 0:
                break

            if retry % 20 == 0 and cmd.strip() not in recv:
                attempt = (150 - retry) // 20
                if boot_seen:
                    now = time.time()
                    if now - last_x_sent >= 0.15:
                        self.ser.write(cmd)
                        last_x_sent = now
                    self.log(f"[WARN] 设备响应较慢，重发握手命令 ({attempt})\n")
                else:
                    self.log("[WARN] 仍在等待设备进入BOOT，请按提示硬件复位后继续\n")

            time.sleep(0.05)

        self.log("[ERROR] 等待设备进入XMODEM超时\n")
        self._queued_run_cmd = False
        return False

    def _stop_last_transmission(self):
        if not self.ser or not self.ser.is_open:
            return

        recv = b""
        for _ in range(8):
            if self.burn_stop.is_set():
                return
            try:
                self.ser.write(b"\x18\x18\x18")
            except Exception:
                return
            time.sleep(0.2)
            recv += self._read_serial_for(0.8)
            if b" bytes received" in recv:
                return

    def _run_firmware_after_burn(self):
        if not self.ser or not self.ser.is_open:
            return
        return

    def _read_serial_for(self, seconds):
        if not self.ser or not self.ser.is_open:
            return b""

        recv = b""
        deadline = time.time() + seconds
        while time.time() < deadline:
            if not self.ser or not self.ser.is_open:
                break
            try:
                chunk = self.ser.read(self.ser.in_waiting or 1)
            except Exception:
                break
            if chunk:
                recv += chunk
                self.log(chunk.decode(errors="replace"))
            else:
                time.sleep(0.02)
        return recv

    def _x_getc(self, size, timeout=8):
        if self.burn_stop.is_set() or not self.ser or not self.ser.is_open:
            return None
        if self._xmodem_prefetched:
            if size <= len(self._xmodem_prefetched):
                data = self._xmodem_prefetched[:size]
                self._xmodem_prefetched = self._xmodem_prefetched[size:]
                return data
            data = self._xmodem_prefetched
            self._xmodem_prefetched = b""
            rest = self.ser.read(size - len(data))
            merged = data + (rest or b"")
            return merged or None
        data = self.ser.read(size)
        return data or None

    def _x_putc(self, data, timeout=8):
        if self.burn_stop.is_set() or not self.ser or not self.ser.is_open:
            return None

        try:
            sent = self.ser.write(data)
        except Exception:
            return None

        if len(data) >= 4:
            payload_bytes = 0
            if data[0] == 0x01:
                payload_bytes = 128
            elif data[0] == 0x02:
                payload_bytes = 1024
            elif len(data) >= 1029:
                payload_bytes = 1024
            elif len(data) >= 133:
                payload_bytes = 128

            if payload_bytes:
                self.sent_bytes += payload_bytes

            if self.total_bytes > 0:
                progress = int(min(self.sent_bytes, self.total_bytes) * 100 / self.total_bytes)
                self._set_progress(progress)

        return sent

    def _set_progress(self, value):
        value = max(0, min(100, int(value)))
        sent = min(self.sent_bytes, self.total_bytes) if self.total_bytes > 0 else self.sent_bytes
        self.progress_signal.emit(value, sent, self.total_bytes)

    def _apply_progress(self, value, sent, total):
        self.progress.setValue(value)
        if total > 0:
            self.progress.setFormat(f"{value}% ({sent / (1024 * 1024):.2f}/{total / (1024 * 1024):.2f} MB)")
        else:
            self.progress.setFormat(f"{value}%")

    def closeEvent(self, event):
        self._on_close()
        event.accept()

    def _on_close(self):
        self.auto_send_timer.stop()
        self._stop_realtime_log_file(emit_notice=False)
        self.stop_burn()
        self.close_serial()



def main():
    if os.name == "nt":
        try:
            import ctypes

            ctypes.windll.shell32.SetCurrentProcessExplicitAppUserModelID("FCM362K.DownloadTool")
        except Exception:
            pass

    app = QApplication(sys.argv)
    _apply_light_theme(app)
    icon = _resolve_app_icon()
    if not icon.isNull():
        app.setWindowIcon(icon)
    win = DownloadToolGUI()
    win.detect_ports()
    win.show()
    sys.exit(app.exec())


if __name__ == "__main__":
    main()
