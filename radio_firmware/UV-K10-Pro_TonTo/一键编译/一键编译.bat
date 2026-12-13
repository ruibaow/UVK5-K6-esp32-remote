@echo off
chcp 65001 >nul
cd /d "%~dp0"
echo ============================================================
echo  UV-K10 Pro (TonTo v1.0.2) CAT 注入固件 一键编译
echo  只编译，不烧录。刷机请用 K10 DFU 工具自行完成。
echo ============================================================
echo.
where python >nul 2>nul
if errorlevel 1 (
    echo [错误] 未找到 python，请先安装 Python 3 并加入 PATH。
    pause
    exit /b 1
)
python build_cat_k10.py %*
echo.
pause
