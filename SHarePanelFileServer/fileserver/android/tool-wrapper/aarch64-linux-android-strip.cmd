@echo off
REM Wrapper: 让 Qt/androiddeployqt 用 llvm-strip 替代 aarch64-linux-android-strip
REM NDK r23 开始 strip 工具名变了，Qt 5.15.2 还在用旧名字
"%ANDROID_NDK_ROOT%\toolchains\llvm\prebuilt\windows-x86_64\bin\llvm-strip.exe" %*
