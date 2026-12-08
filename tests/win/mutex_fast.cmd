@echo off
rem HOS_MUTEX_FAST without the game (tests\win\mutex_fast.py): host\nn_os_sync.c and host\hos_svc.c with the switch unset, 0 and 1 (on: nn::os mutexes and condition variables by Horizon's user-mode protocol in the guest's own structures, the kernel side only on contention), also with HOS_KERNEL_WAITADDR=1 (the kernel side's blocked threads wait on a word of their own with WaitOnAddress, host\hos_kwait.h); the cost lines side by side, the hook sites and the sdk instructions it copies.
rem Usage: tests\win\mutex_fast.cmd [--work FOLDER] (FOLDER: the work folder of a lift, default WORK_DIR: its sa\gen headers and sa\image).
setlocal
call "%~dp0..\..\scripts\win_env.cmd" || exit /b 1
set "PYTHONIOENCODING=utf-8"
python -u "%~dp0mutex_fast.py" %*
