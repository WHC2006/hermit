# 任务：为 hello 项目写 Makefile

工作区里只有 `hello.c` 和 `tests/expect.txt`，还没有 Makefile。请：

1. 新建 `Makefile`（注意：命令行必须用 TAB 缩进），包含以下目标：
   - `all`（默认目标）：用 `cc -std=c11 -Wall -Wextra -O2 -o hello hello.c` 编译出 `hello`；
   - `test`：依赖 `hello`，运行 `./hello > tests/actual.txt`，再用 `diff -u tests/expect.txt tests/actual.txt` 比较；
   - `clean`：删除 `hello` 和 `tests/actual.txt`；
   - 把 `all test clean` 声明为 `.PHONY`。
2. 运行 `make clean && make test`，确认通过。
3. 用一句话说明结果。
