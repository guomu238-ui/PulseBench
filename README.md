# PulseBench — 高性能 C++20 异步 HTTP 压测与性能评估引擎

[![PulseBench CI & Pages](https://github.com/guomu238-ui/PulseBench/actions/workflows/ci.yml/badge.svg)](https://github.com/guomu238-ui/PulseBench/actions/workflows/ci.yml)

**PulseBench** 是一个零重型第三方依赖、跨平台、安全合规的现代 **C++20 高并发异步 HTTP/1.1 性能压测引擎与静态可视化评估看板**。

- **在线性能看板（GitHub Pages）**：`https://guomu238-ui.github.io/PulseBench/`（由 GitHub Actions 在 `ubuntu-latest` 真实编译运行 `epoll` 压测后自动更新）
- **核心技术栈**：`C++20` · `CMake` · `Linux epoll / Windows WSAPoll` · `HTTP/1.1 Keep-Alive` · `GoogleTest` · `HTML/CSS/SVG/JS` · `GitHub Actions (ASan/UBSan)`

---

## 一、核心工程特性

1. **零重型外部依赖的跨平台异步内核**
   - 核心引擎与内置基准靶机 100% 基于 **C++20 标准库 + OS 原生 Socket / I/O 多路复用 API**（Linux 原生 `epoll`、Windows 原生 `WSAPoll`），不依赖 Boost、libcurl、OpenSSL 或 Docker。
   - 仅在开启单元测试时通过 CMake `FetchContent` 引入固定版本 GoogleTest（`v1.17.0`）。
2. **HTTP/1.1 Keep-Alive 长连接复用与高效内存复用**
   - 支持 `GET` / `POST`、自定义请求头（`--header`，最多 32 个）、字符串/文件请求体（`--body` / `--body-file`，最大 1 MiB，POST 非空体自动补齐 `Content-Length` 与 `Content-Type: application/json`）。
   - 网络收发热路径零逐请求堆分配：请求报文在连接构造阶段一次性预拼装，每条连接预分配固定 16 KiB 读缓冲与解析缓冲复用；增量响应解析器完整支持 `Content-Length` 与 `Transfer-Encoding: chunked`（含逐字节半包、多响应粘包精确消费与 HTTP 走私帧头拦截）。
3. **每线程无锁采样与微秒级精准分位统计**
   - 每个 Worker 线程独享 `EventLoop`、连接分片与 `alignas(64)` 缓存行对齐的 `WorkerMetrics`（编译期静态断言防 False Sharing），采样热路径零互斥锁与零全局原子竞争（每线程初始预留 16,384 条微秒样本，超量后按需扩容以保存全量样本）。
   - 压测结束后统一归并排序计算无近似误差的 R-7 线性插值百分位（`P50 / P90 / P95 / P99 / P99.9`）、5 档微秒级分桶（`<1ms` / `1-5ms` / `5-10ms` / `10-50ms` / `>50ms`）与吞吐带宽（`MB/s`）。
4. **三大压测模式与全阶梯自动化阈值门禁**
   - **持续时间模式（`run`）**：满负载持续施压，探测极限吞吐与长连接复用效率。
   - **恒定 QPS 限速模式（`--qps`）**：基于单调时钟定时调度与突发上限保护，平滑精准限速。
   - **并发梯度扩展套件（`suite`）**：一键按 `4 / 16 / 32 / 64` 或 `10 / 50 / 100 / 200` 并发梯度实测，自动捕捉峰值 QPS 与 P99 饱和拐点，并**逐档校验全部并发阶梯门禁**（任一阶梯超标即判整体门禁失败，绝不漏报）。
   - **阈值门禁（`gate`）**：依据 `P99`、错误率与最低 `QPS` 阈值返回标准 CI 退出码（`0` 通过、`1` 门禁失败或运行出错、`2` 参数/安全校验拒绝）。
5. **双层 Loopback-Only 安全合规锁 + 内置异步本机靶机**
   - 从 URL 解析层与 `getaddrinfo` 后置 `is_loopback_sockaddr` 双层强制仅允许回环目标（`127.0.0.1`、`localhost`、`::1`），严格拦截公网/私网 IP、八进制/十六进制/整数 IP 混淆、userinfo `@` 混淆、反斜杠、CRLF 注入与帧头覆写。
   - 内置由 `EventLoop` 异步驱动的本机基准靶机 `BenchServer`（仅绑定 `127.0.0.1`），提供 `/fast`、`/payload`、非阻塞定时队列驱动的 `/slow`、定点精确错误率的 `/flaky` 及 `POST /echo`，既支持 100% 自闭环演示，也可直接压测本机启动的任意 Web 服务。
6. **零外网 CDN、双模式秒开的静态可视化看板（`dashboard/`）**
   - 纯原生 HTML/CSS/SVG/JS（零外部 CDN、纯 DOM `textContent` 构建防 XSS），支持深浅主题切换、双轴并发拐点曲线、微秒级延迟分布柱状图、8 阶全分位阶梯、错误分类诊断、历史趋势与 Run A vs Run B 回归对比。
   - C++ 引擎原子生成 `report.json`、`history.json` 与 HTML 安全转义的 `bundle.js`，支持 HTTP/GitHub Pages 实时拉取与本地双击 `dashboard/index.html` 离线零报错打开。

---

## 二、系统架构

```mermaid
flowchart TD
    CLI["PulseBench CLI (run / suite / gate / server)"] --> GUARD["双层安全校验: URL 白名单 + Header 防走私 + sockaddr 回环锁"]
    GUARD --> ORCH["多线程编排器 BenchRunner (std::latch 同步起跑)"]

    subgraph ENGINE["C++20 核心压测引擎 (每线程独享 EventLoop + 无锁采样)"]
        LOOP["跨平台异步事件循环 (Linux epoll / Windows WSAPoll)"]
        HTTP["非阻塞 HTTP/1.1 Keep-Alive 客户端 (GET/POST + 增量解析器)"]
        RATE["三模式调度: Duration / ConstantQps / ScalingSuite"]
        HIST["alignas(64) WorkerMetrics -> R-7 百分位与 5 档微秒分桶"]
    end

    subgraph TARGET["本机压测目标 (127.0.0.1 / localhost / ::1)"]
        SRV["内置异步靶机 BenchServer (/fast | /payload | /slow | /flaky | POST /echo)"]
        LOCAL["任意本机启动的 HTTP 服务 (如 FastAPI / Spring Boot / Go)"]
    end

    ORCH --> ENGINE
    RATE --> LOOP
    HTTP --> LOOP
    LOOP <-->|"Keep-Alive 长连接复用"| SRV
    LOOP -.->|"回环压测"| LOCAL
    LOOP --> HIST

    HIST --> WRITER["零依赖 RFC 8259 报告引擎 (原子写盘 + 目录锁)"]
    WRITER --> DATA["dashboard/data/report.json + history.json + bundle.js"]
    HIST --> GATE["性能阈值门禁 (退出码 0 / 1 / 2)"]
    DATA --> DASH["纯静态中文性能评估看板 (dashboard/index.html)"]
    DASH --> CI["GitHub Actions (GCC + ASan/UBSan + epoll 梯度压测 -> Pages)"]
```

---

## 三、目录结构

```text
PulseBench/
├── CMakeLists.txt                       # C++20 构建配置（含 Werror / ASan / UBSan / CTest）
├── include/pulsebench/
│   ├── config.hpp                       # URL/Header/Body 安全校验与压测配置
│   ├── event_loop.hpp                   # 跨平台异步 I/O 事件循环抽象
│   ├── http_client.hpp                  # 增量 HTTP/1.1 解析器与非阻塞 Keep-Alive 客户端
│   ├── metrics.hpp                      # 64B 对齐无锁采样器、R-7 百分位与阈值门禁
│   ├── bench_server.hpp                 # 内置异步本机基准靶机接口
│   ├── runner.hpp                       # 多线程编排器（Duration / ConstantQps / ScalingSuite）
│   └── report_writer.hpp                # 标准化 JSON / 历史 / 离线 bundle.js 生成器
├── src/
│   ├── main.cpp                         # 统一 CLI（run / suite / gate / server / --check-url）
│   ├── config.cpp
│   ├── metrics.cpp
│   ├── http_client.cpp
│   ├── bench_server.cpp
│   ├── runner.cpp
│   ├── report_writer.cpp
│   ├── report_json.hpp                  # 内部零依赖 RFC 8259 JSON 解析与安全序列化
│   └── net/
│       ├── socket_utils.hpp/.cpp        # 跨平台 RAII Socket 与 Winsock 生命周期管理
│       ├── http_wire.hpp                # HTTP 词法与数字解析工具
│       ├── epoll_loop.cpp               # Linux 原生 epoll 后端
│       └── win_poll_loop.cpp            # Windows 原生 WSAPoll 后端
├── tests/                               # 114 项 GoogleTest 单元与端到端集成测试
│   ├── test_config_and_guard.cpp
│   ├── test_metrics.cpp
│   ├── test_socket_utils.cpp
│   ├── test_http_parser.cpp
│   ├── test_event_loop_and_server.cpp
│   ├── test_e2e_bench.cpp
│   └── test_report_writer.cpp
├── dashboard/                           # 纯静态零 CDN 性能评估看板（支持离线双击）
│   ├── .nojekyll
│   ├── index.html
│   ├── styles.css
│   ├── app.js
│   └── data/                            # 真实运行产出的 report.json / history.json / bundle.js
└── .github/workflows/ci.yml             # Ubuntu GCC + ASan/UBSan + 真机 epoll 压测 + Pages
```

---

## 四、编译与运行指南

### 1. Linux（GCC / Clang + CMake）

```bash
# Release 编译与全量单测（114 项）
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DPULSEBENCH_WERROR=ON
cmake --build build --parallel
ctest --test-dir build --output-on-failure

# 开启 ASan + UBSan 内存与未定义行为检查
cmake -S . -B build-san -DCMAKE_BUILD_TYPE=RelWithDebInfo -DPULSEBENCH_ENABLE_SANITIZERS=ON
cmake --build build-san --parallel
ctest --test-dir build-san --output-on-failure
```

### 2. Windows（MinGW-W64 GCC + Ninja 或 MSVC 2022）

> 若源码位于包含非 ASCII 字符的路径下，建议先通过 `subst P: '<项目路径>'` 映射纯英文盘符以避开 Ninja / GoogleTest 路径发现限制。

```powershell
# MinGW GCC + Ninja
cmake -S . -B build-mingw -G Ninja -DCMAKE_BUILD_TYPE=Release -DPULSEBENCH_WERROR=ON
cmake --build build-mingw
ctest --test-dir build-mingw --output-on-failure

# MSVC 2022
cmake -S . -B build-msvc -G "Visual Studio 17 2022" -A x64 -DPULSEBENCH_WERROR=ON
cmake --build build-msvc --config Release
ctest --test-dir build-msvc -C Release --output-on-failure
```

---

## 五、常用压测命令示例

```bash
# 1. 一键自闭环并发梯度压测并生成看板数据（GET /fast）
./build/pulsebench suite --self-server --path /fast \
  --threads 2 --scaling 4,16,32,64 --duration-sec 1 \
  --max-p99-ms 50 --out-dir dashboard/data

# 2. 自闭环 POST JSON 写接口压测（带自定义请求头）
./build/pulsebench run --self-server --method POST --path /echo \
  --header "X-Bench-Client: PulseBench" \
  --body '{"order_id":1001,"qty":2}' \
  --threads 2 --connections 16 --duration-sec 2 \
  --max-p99-ms 50 --out-dir dashboard/data

# 3. 恒定 QPS 限速压测
./build/pulsebench run --self-server --path /fast \
  --threads 2 --connections 8 --duration-sec 2 --qps 200

# 4. 故障场景门禁校验（/slow 触发 P99 超标 -> 退出码 1；/flaky 触发错误率超标 -> 退出码 1）
./build/pulsebench gate --self-server --path "/slow?ms=60" --threads 2 --connections 8 --duration-sec 1 --max-p99-ms 25
./build/pulsebench gate --self-server --path "/flaky?rate=0.25" --threads 2 --connections 8 --duration-sec 1 --max-error-rate 0.05

# 5. 压测本机启动的任意后端服务（仅允许 127.0.0.1 / localhost / ::1）
./build/pulsebench suite --url http://127.0.0.1:8000/api/products \
  --threads 4 --scaling 10,50,100,200 --duration-sec 3 \
  --out-dir dashboard/data
```

生成报告后，直接双击 `dashboard/index.html`（离线模式读取 `bundle.js`）或用任意静态 HTTP 服务托管 `dashboard/` 即可查看完整交互式图表。

---

## 六、本机实测参考数据（Windows x86_64 · WSAPoll · 2 线程）

| 压测场景 | 模式 | 并发连接数 | 实测 QPS | P95 (ms) | P99 (ms) | 错误率 | 门禁结果 |
| :--- | :---: | :---: | :---: | :---: | :---: | :---: | :---: |
| `GET /fast` 梯度峰值 | `suite` | `32`（`4/16/32/64`） | **47,216.5** | `1.08` | `2.08` | `0.000%` | `PASS (0)` |
| `POST /echo` JSON 梯度 | `suite` | `64`（`4/16/32/64`） | **31,861.3** | `5.37` | `9.41` | `0.000%` | `PASS (0)` |
| `GET /slow?ms=60` 故障注入 | `gate` | `8` | `118.8` | `63.30` | `63.31` | `0.000%` | `FAIL (1)` |
| `GET /flaky?rate=0.25` 故障注入 | `gate` | `8` | `51,020.2` | `0.25` | `0.46` | `24.999%` | `FAIL (1)` |

> 更多 Linux `epoll` 真机梯度压测数据与 ASan/UBSan 校验日志可在仓库 GitHub Actions 工作流与 GitHub Pages 在线看板中实时查看。

---

## 七、安全合规声明

PulseBench 仅用于**本机开发环境与授权自闭环基准测试**。客户端在 URL 解析与底层 Socket 地址层均强制执行 `Loopback-Only` 安全策略，拒绝向外部公网域名、公网 IP 或局域网第三方主机发起压测请求。
