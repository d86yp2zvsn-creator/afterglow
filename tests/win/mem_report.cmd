@echo off
rem HOS_MEM_REPORT / HOS_MEM_TRIM / HOS_SHADER_PAGEOUT without the game (tests\win\mem_report.py): host\win\mem_report.c's report of a fake guest window, private, heap and write-combined blocks and stacks, the blocks' names (hos_mem_tag) with the switch set and unset and a full tag table, its thread with the switches unset, 0 and set, and the trim and the shader pool page-out (HOS_SHADER_PAGEOUT) after a 640 MB growth; heaps destroyed while reports read them (no crash, no heap left locked).
rem Usage: tests\win\mem_report.cmd [--keep]
setlocal
call "%~dp0..\..\scripts\win_env.cmd" || exit /b 1
set "PYTHONIOENCODING=utf-8"
python -u "%~dp0mem_report.py" %*
