# csilk Documentation

[English](index.md) | [中文](zh-CN/index.md)

> **Version**: 2.0.3 | **Last updated**: 2026-12-10

csilk is a lightweight (~150KB static binary, < 2MB RSS per 10K keep-alive connections) HTTP web framework written in C, delivering **P99 latency ≤ 5ms under 10K QPS** on commodity hardware. Built on **libuv (with Linux `UV_USE_IO_URING=1` runtime support)**, llhttp, nghttp2, and yyjson, it achieves ~50K QPS throughput (4-core single worker) with linear scaling to ~200K QPS on 16-core multi-worker mode. Developers **MUST** compile with C23 support (GCC 13+ or Clang 19+). Public API **MUST** be used through the `csilk_ctx_t*` opaque handle — direct struct access is **NOT** part of the stable ABI. All resource management **SHOULD** prefer arena allocation (~3 CPU instructions per alloc, ≤ 5ns reset) over heap `malloc`/`free`.

## Project Architecture Overview

```mermaid
%%{init: {'theme': 'base', 'themeVariables': {'background': '#2E3440','primaryColor':'#81A1C1','primaryBorderColor':'#4C566A','primaryTextColor':'#ECEFF4','secondaryColor':'#3B4252','secondaryBorderColor':'#434C5E','secondaryTextColor':'#D8DEE9','lineColor':'#81A1C1','textColor':'#ECEFF4','mainBkg':'#3B4252','nodeBorder':'#4C566A','clusterBkg':'#2E3440','clusterBorder':'#4C566A','titleColor':'#ECEFF4','edgeLabelBackground':'#3B4252','nodeTextColor':'#ECEFF4'}, 'flowchart': {'htmlLabels': true, 'curve': 'basis'}}}%%
graph TB
    subgraph Application["fa:fa-code Application & T1 csilk_app"]
        H["fa:fa-code Business Handlers"]
        APP["fa:fa-cube csilk_app_t & Route Groups"]
        CORE_MW["fa:fa-plug Core Middleware<br/>Recovery | Logger | CORS | Gzip | Static | Multipart | SSE | RequestID | Validate"]
    end

    subgraph T1_Core["fa:fa-cogs T1 Web Core (base -> runtime -> http -> app)"]
        SRV["fa:fa-server Server & Multi-Worker<br/>(libuv + SO_REUSEPORT)"]
        H12["fa:fa-exchange HTTP/1.1 (llhttp) | HTTP/2 (nghttp2)<br/>WebSocket | TLS/SNI | Outbound Client"]
        RTR["fa:fa-sitemap Trie + SIMD Router & RCU Hot-Reload"]
        CTX["fa:fa-memory Context (csilk_ctx_t) & Arena Allocator"]
        CFG["fa:fa-cog YAML Config & Plugin/SPI Loader"]
    end

    subgraph T2_Modules["fa:fa-cubes T2 Optional Modules (CSILK_BUILD_STABLE=ON)"]
        MW_T2["fa:fa-shield csilk_middleware<br/>JWT/JWKS | Session | RateLimit | WAF | CSRF | CircuitBreaker"]
        DB_T2["fa:fa-database csilk_db<br/>SQLite / PostgreSQL (+ optional CORM) & Migrations"]
        MQ_T2["fa:fa-envelope csilk_mq<br/>Event Bus | PubSub | Group-Commit WAL"]
        OBS_T2["fa:fa-eye csilk_observability<br/>Metrics | OTLP Trace | Flamegraph | Admin/APM"]
        OAPI_T2["fa:fa-book csilk_openapi<br/>OpenAPI 3.0 | Swagger UI | Reflection"]
    end

    subgraph Contrib_Ext["fa:fa-puzzle-piece Standalone contrib/ & Companion"]
        CONTRIB["fa:fa-plug contrib/: HTTP/3 (ngtcp2) | gRPC | Permission | WASM | db-drivers"]
        AI_REPO["fa:fa-robot Companion: csilk-dev/csilk-ai (AI / Vector / Raft / MCP)"]
    end

    subgraph Dependencies["fa:fa-hdd Core Dependencies"]
        UV["fa:fa-cogs libuv (UV_USE_IO_URING=1 on Linux)"]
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

## Key Resources

| Document                                        | Description                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                        |
| ----------------------------------------------- | ---------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| [First App](first-app.md)                       | **5-minute guide**: build, run Hello World, add middleware, integrate csilk into your own project                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                 |
| [Getting Started](getting-started.md)           | Build, install, and run your first server                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                          |
| [Cheatsheet](cheatsheet.md)                     | Hard rules, common pitfalls, and idiomatic patterns (memory, threading, middleware, return values, testing, commits)                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                |
| [Architecture](architecture.md)                 | High-level architecture, core design principles, and component dependency map                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                      |
| [Comparative Performance Whitepaper](design/comparative-benchmark-whitepaper.md) | Hardcore quantitative benchmarking against Nginx, Drogon, Actix-web, and Go `net/http` on QPS, P99 latency, and memory footprint                                                                                                                                                                                                                                                                                                                                                                                                        |
| [Performance Tuning](performance-tuning.md)     | Comprehensive guide to optimizing P99 latency and maximizing throughput                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                            |
| [Architecture Deep Dives](module-design/)       | In-depth analysis of core subsystems: I/O backend (libuv, io_uring-capable on Linux), RCU hot reload, connection management, HTTP/2 stack, security middleware, MCP protocol                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                          |
| [Module Design](module-design/)                 | Deep dives into core module internals: [Server](module-design/server.md), [App Layer](module-design/app.md), [Router](module-design/router.md), [Context](module-design/context.md), [Arena](module-design/arena.md), [Middleware](module-design/middleware.md), [Data](module-design/data.md), [Messaging](module-design/messaging.md), [Security](module-design/security.md), [Protocols](module-design/protocols.md), [Drivers](module-design/drivers.md), [Metrics](module-design/metrics.md), [AI](module-design/ai.md), [Workflow](module-design/workflow.md), [Reflection](module-design/reflection.md), [Crypto](module-design/crypto.md), [Hooks](module-design/hooks.md) |
| [User Manual](user-manual/)                     | Configuration, middleware development, security, AI engine, workflows, database, MQ, deployment, hooks, reflection, admin dashboard, and Python bindings                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                          |
| [Python Bindings Manual](user-manual/python.md) | Installation, classes reference, and AI workflow orchestration guides                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                              |
| [API Reference](html/index.html)                | Doxygen-generated API documentation                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                |
| [Roadmap](meta/ROADMAP.md)                      | Canonical roadmap: v1.5.0 state, completed milestones, and the next-LTS feature convergence plan; ABI report ([ABI Report](meta/ABI_REPORT.md))                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                     |

## Quick Start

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
