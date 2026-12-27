# MiniOJ

[![CI](https://github.com/genius-pei/oj-vibe_coding/actions/workflows/ci.yml/badge.svg)](https://github.com/genius-pei/oj-vibe_coding/actions/workflows/ci.yml)
[![License: MIT](https://img.shields.io/badge/License-MIT-yellow.svg)](LICENSE)

> 面向**算法训练与教学**的轻量级在线判题系统，提供接近 LeetCode 的做题体验。
> 支持 C、C++17、Python 3 代码评测，并区分 AC、WA、TLE、CE、MLE、RE。
>
> [需求规格](./SPEC.md) · [API 文档](./API.md) · [部署指南](./DEPLOY.md) · [自动化测试](./web自动化测试文档.md)

## 在线演示

线上实例已部署，可直接体验：

- **HTTPS（推荐）**：<https://amended-schools-personals-bloggers.trycloudflare.com/> —— 落地页 → 题单 → 提交代码
- 直连 IP（备用）：<http://122.51.84.172/>
- 健康检查：`/healthz`

> HTTPS 入口经 Cloudflare 隧道转发：实例部署在大陆节点且未做 ICP 备案，直接用自有域名访问会被运营商拦截，隧道是绕过这一限制、同时又拿到有效证书的最省事做法。隧道重启后地址会变。

> 演示实例为公网开放环境，仅供体验，请勿提交敏感内容，也不要使用真实密码注册。
> 管理后台不对公网开放演示账号；需要查看后台请在自己的实例上用 `minioj-seed` 初始化。
> 登录 / 注册按来源 IP 限速 10 次/分钟、提交接口 20 次/分钟，超限返回 `429`；隧道流量按 `CF-Connecting-IP` 还原真实来源。

## 界面预览

| 落地页 | 题单 |
|---|---|
| ![落地页](docs/screenshots/landing.png) | ![题单](docs/screenshots/problems.png) |

题目详情页：左侧题面，右侧内置 C++ 编辑器（语法高亮、模板加载、一键提交）：

![题目详情](docs/screenshots/problem.png)

## 项目简介

MiniOJ 将静态 Web 前端、C++17 HTTP 后端、MySQL 题库与受资源限制的代码评测流程组合为一个可自行部署的在线判题系统。仓库包含数据库结构、示例题目、部署配置和自动化测试文档。

## 主要功能

- **代码评测**：编译并运行 C/C++ 提交，解释执行 Python 3 提交（先用 `py_compile` 做语法检查，语法错误判 CE），返回 AC / WA / TLE / CE / MLE / RE 结果。
- **题库管理**：维护题目、测试数据、标签和用户数据。
- **账户与权限**：Session Cookie 登录，管理员 API 按角色鉴权。
- **评测资源限制**：CPU 时间与输出大小用 `setrlimit` 限制；内存在 cgroup v2 的 `memory.max` 下强制、由 `memory.peak` 与 `memory.events` 的 `oom_kill` 判定 MLE（cgroup 不可用时退回 `RLIMIT_AS` + `ru_maxrss`）；评测进程在 exec 前安装 seccomp 过滤器，拒绝 `socket` 等网络系统调用（返回 EPERM）。使用 FIFO 队列调度任务。
- **部署与运维**：提供 MySQL、systemd、nginx 部署说明及健康检查。

## 技术栈

- 后端：C++17、cpp-httplib、MySQL、jsoncpp
- 前端：HTML、CSS、JavaScript
- 反向代理与静态服务：nginx
- 构建：CMake、Ninja

## 构建后端

在 Ubuntu / Debian 上安装编译工具与依赖后，在仓库根目录执行：

```bash
cmake -S backend -B backend/build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build backend/build -j$(nproc)
```

运行完整系统还需要 MySQL、`.env` 配置和 nginx。请按 [部署指南](./DEPLOY.md) 完成数据库初始化、服务启动和前端配置。生产环境应使用 `minioj-seed` 初始化管理员；该工具会生成随机密码并输出到终端。请为数据库设置自己的强密码，并通过 HTTPS 提供公网访问。

> `minioj-reset-for-tests` 会清空数据库并创建固定测试账号，只能用于一次性本地或 CI 测试数据库。不要在生产或公网实例运行。

## 测试

```bash
# API 冒烟测试（需要已启动的测试环境）
./api-smoke.sh

# Web 自动化测试（详见测试文档）
cd test && python3 -m pytest
```

## 项目结构

```text
backend/       C++17 后端、数据库访问与代码评测
frontend/      静态页面、样式、脚本与 nginx 配置
SPEC.md        需求规格与评测机制
API.md         HTTP API 文档
DEPLOY.md      MySQL、后端服务与 nginx 部署指南
api-smoke.sh   API 冒烟测试
test/          自动化测试
```

## 设计与安全说明

MiniOJ 面向学习与小规模教学场景。代码评测会执行用户提交的程序；部署时请使用专用低权限账户、隔离的测试环境和 HTTPS，并遵循部署文档配置网络访问与凭据。
