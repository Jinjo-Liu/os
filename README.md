# 多道程序缓冲区协同操作仿真与调度分析系统（OS 课设题目 1）

燕山大学 2024 级软件工程 6 班 · 汉大帮小组

## 开发前必读

详细接口定义、各人文件归属和 AI 开工提示词见 [`docs/接口文档与任务说明.md`](docs/接口文档与任务说明.md)。

### 团队 Git 协作规矩
1. `git clone https://github.com/Jinjo-Liu/os.git` 拉取代码后，立刻切到自己的分支开发：
   - 刘阳：`git checkout -b dev-liu`
   - 宋宸宇：`git checkout -b dev-song`
   - 左恒健：`git checkout -b dev-zuo`
   - 王梓航：`git checkout -b dev-wang`
2. **禁止直接 push 到 `main` 分支**，每天下班前 `git push origin dev-xxx` 推送到自己的分支，由组长统一合并。
3. **禁止私自修改 `include/common/` 下的 5 个冻结头文件**，有改动必须在群里同步确认。

### 编译说明（统一 MinGW-w64 64-bit）
- 核心模块与自测程序（默认 `BUILD_GUI=OFF`，**不需要装 Qt**）：
  ```powershell
  cmake -B build -G "MinGW Makefiles" -DBUILD_GUI=OFF
  cmake --build build -j4
  ```
- 编译 Qt 图形界面（左恒健及联调打包时使用，按实际 Qt 安装路径替换）：
  ```powershell
  cmake -B build-gui -G "MinGW Makefiles" -DBUILD_GUI=ON -DCMAKE_PREFIX_PATH="C:/Qt/6.8.0/mingw_64"
  cmake --build build-gui -j4
  ```
