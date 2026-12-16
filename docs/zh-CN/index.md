# csilk 文档

> **版本**: 2.0.4 | **最后更新**: 2026-12-16

[English](../index.md) | [中文](index.md)

csilk 是一个轻量级（静态二进制文件约 150KB，每 1 万个保持连接约 < 2MB RSS）的 C 语言 HTTP Web 框架，在通用硬件上实现了 **10K QPS 下 P99 延迟 ≤ 5ms**。基于 **libuv（Linux 支持运行时 `UV_USE_IO_URING=1`）**、llhttp、nghttp2 和 yyjson 构建，单工作线程模式下可实现约 50K QPS 的吞吐量，16 核多工作线程模式下线性扩展至约 200K QPS。开发者 **必须**使用支持 C23 的编译器（GCC 13+ 或 Clang 19+）进行编译。公共 API **必须**通过 `csilk_ctx_t*` 不透明句柄使用——直接访问结构体 **不属于** 稳定 ABI 的一部分。所有资源管理 **应该**优先使用 arena 分配（每次分配约 3 条 CPU 指令，重置 ≤ 5ns）而非堆 `malloc`/`free`。

## 项目架构概览

```mermaid
%%{init: {'theme': 'base', 'themeVariables': {'background': '#2E3440','primaryColor':'#81A1C1','primaryBorderColor':'#4C566A','primaryTextColor':'#ECEFF4','secondaryColor':'#3B4252','secondaryBorderColor':'#434C5E','secondaryTextColor':'#D8DEE9','lineColor':'#81A1C1','textColor':'#ECEFF4','mainBkg':'#3B4252','nodeBorder':'#4C566A','clusterBkg':'#2E3440','clusterBorder':'#4C566A','titleColor':'#ECEFF4','edgeLabelBackground':'#3B4252','nodeTextColor':'#ECEFF4'}, 'flowchart': {'htmlLabels': true, 'curve': 'basis'}}}%%
graph TB
    subgraph Application["fa:fa-code 应用层 & T1 csilk_app"]
        H["fa:fa-code 业务处理器"]
        APP["fa:fa-cube csilk_app_t 与路由组"]
        CORE_MW["fa:fa-plug 核心内置中间件<br/>Recovery | Logger | CORS | Gzip | Static | Multipart | SSE | RequestID | Validate"]
    end

    subgraph T1_Core["fa:fa-cogs T1 Web Core (base -> runtime -> http -> app)"]
        SRV["fa:fa-server Server 与多 Worker<br/>(libuv + SO_REUSEPORT)"]
        H12["fa:fa-exchange HTTP/1.1 (llhttp) | HTTP/2 (nghttp2)<br/>WebSocket | TLS/SNI | 出站 HTTP 客户端"]
        RTR["fa:fa-sitemap Trie + SIMD 路由与 RCU 热重载"]
        CTX["fa:fa-memory Context (csilk_ctx_t) 与 Arena 分配器"]
        CFG["fa:fa-cog YAML 配置与插件/SPI 加载器"]
    end

    subgraph T2_Modules["fa:fa-cubes T2 可选领域模块 (CSILK_BUILD_STABLE=ON)"]
        MW_T2["fa:fa-shield csilk_middleware<br/>JWT/JWKS | Session | 限流 | WAF | CSRF | 熔断器"]
        DB_T2["fa:fa-database csilk_db<br/>SQLite / PostgreSQL (+ 可选 CORM) 与迁移引擎"]
        MQ_T2["fa:fa-envelope csilk_mq<br/>事件总线 | PubSub | 组提交 WAL"]
        OBS_T2["fa:fa-eye csilk_observability<br/>指标 | OTLP 追踪 | 火焰图 | Admin/APM 面板"]
        OAPI_T2["fa:fa-book csilk_openapi<br/>OpenAPI 3.0 | Swagger UI | 结构体反射"]
    end

    subgraph Contrib_Ext["fa:fa-puzzle-piece 独立扩展 contrib/ 与伴生仓库"]
        CONTRIB["fa:fa-plug contrib/: HTTP/3 (ngtcp2) | gRPC | Permission | WASM | db-drivers"]
        AI_REPO["fa:fa-robot 伴生仓库: csilk-dev/csilk-ai (AI / Vector / Raft / MCP)"]
    end

    subgraph Dependencies["fa:fa-hdd 核心依赖"]
        UV["fa:fa-cogs libuv (Linux 支持 UV_USE_IO_URING=1)"]
        LL["fa:fa-file-code llhttp & nghttp2"]
        YY["fa:fa-code yyjson"]
        SSL["fa:fa-lock OpenSSL (TLS 1.3)"]
        YAML["fa:fa-file-text libyaml & zlib"]
    end

    H --> APP
    APP --> CORE_MW
    CORE_MW --> CTX
    APP --> SRV
    SRV --> H12
    SRV --> RTR
    SRV --> CFG
    H12 --> CTX
    MW_T2 --> CTX
    OBS_T2 --> SRV
    OAPI_T2 --> APP
    CONTRIB -.->|SPI| SRV
    AI_REPO -.->|SPI| SRV
    SRV --> UV
    H12 --> LL
    H12 --> SSL
    CTX --> YY
    CFG --> YAML
```

## 关键资源

| 文档                                        | 描述                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                        |
| ----------------------------------------------- | ---------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| [第一个应用](first-app.md)                       | **5 分钟入门**：构建、运行 Hello World、添加中间件、将 csilk 集成到你自己的项目                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                 |
| [快速入门](getting-started.md)           | 构建、安装并运行你的第一个服务器                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                          |
| [速查表](cheatsheet.md)                     | 硬性规则、常见陷阱与惯用模式（内存、线程、中间件、返回值、测试、提交）                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                |
| [架构](architecture.md)                 | 高层架构、核心设计原则和组件依赖图                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                      |
| [四方性能基准白皮书](design/comparative-benchmark-whitepaper.md) | 对比 Nginx / Drogon / Actix-web / Go `net/http` 在极限 QPS、确定性 P99 延迟及 100K 长连接内存开销的硬核量化数据                                                                                                                                                                                                                                                                                                                                                                                                        |
| [性能调优](performance-tuning.md)     | 优化 P99 延迟和最大化吞吐量的综合指南                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                            |
| [模块设计](module-design/)                 | 核心模块内部深入解析：[Server](module-design/server.md)、[App Layer](module-design/app.md)、[Router](module-design/router.md)、[Context](module-design/context.md)、[Arena](module-design/arena.md)、[Middleware](module-design/middleware.md)、[Data](module-design/data.md)、[Messaging](module-design/messaging.md)、[Security](module-design/security.md)、[Protocols](module-design/protocols.md)、[Drivers](module-design/drivers.md)、[Metrics](module-design/metrics.md)、[AI](module-design/ai.md)、[Workflow](module-design/workflow.md)、[Reflection](module-design/reflection.md)、[Crypto](module-design/crypto.md)、[Hooks](module-design/hooks.md) |
| [用户手册](user-manual/)                     | 配置、中间件开发、安全、AI 引擎、工作流、数据库、消息队列、部署、钩子、反射、管理面板和 Python 绑定                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                          |
| [Python 绑定手册](user-manual/python.md) | 安装、类参考和 AI 工作流编排指南                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                              |
| [API 参考](html/index.html)                | Doxygen 生成的 API 文档                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                |
| [演进路线图](meta/ROADMAP.md)              | 唯一权威路线图：v1.5.0 现状、已完成里程碑与下一 LTS 功能收敛计划；以及 [ABI 报告](meta/ABI_REPORT.md)                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                              |

## 快速开始

```c
#include "csilk/csilk.h"

void hello(csilk_ctx_t* c) {
    csilk_string(c, 200, "Hello World!");
}

int main() {
    csilk_router_t* r = csilk_router_new();
    csilk_router_add(r, "GET", "/hello", (csilk_handler_t[]){hello, NULL}, 1);

    csilk_server_t* s = csilk_server_new(r);
    csilk_server_run(s, 8080);

    csilk_router_free(r);
    csilk_server_free(s);
    return 0;
}
```

更多文档正在翻译中...
