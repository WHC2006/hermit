# 任务：先跑测试，再修，再跑测试

对齐 repro-then-fix / verify-before-claim：先稳定复现，再改，再验收。

1. 先运行 `make test`，看哪些用例失败（此时不要改代码）。
2. 阅读 `strutil.c`，修复导致失败的 bug（不要修改 `tests/` 下的文件）。
3. 再次运行 `make test`，确认全部通过。
4. 用简短中文说明你修了什么，并点名你实际跑过的命令（或写 `not run: …`）。
