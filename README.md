Language: **English** | [中文](README.zh.md)

# cpl-msg

TCP chat server written in C, with native asynchronous local AI capability.
Lightweight, embedded-friendly, no external LLM dependency.

## Features
- **Transport Layer**
  - Self-designed binary packet protocol, fixed header validation & endian conversion
  - Stream segmentation for large payload, fragmented reassembly on client side
  - Robust parser: safe resync logic, avoid parser stall on garbage bytes
  - Non-blocking TCP reactor, isolated eventfd for task notification & shutdown
  - Stable session management, per-connection inflight quota & backpressure control

- **Core Runtime**
  - Thread-safe logging with timestamp & tid
  - Hardened memory pool: shared pool with lock + per-thread private unsync pool for hot path
  - Pointer guard against double free / out-of-range return
  - Graceful worker shutdown, SIGPIPE handled

- **AI Subsystem (Local, No Cloud)**
  - Async inference pool: decouple heavy AI compute from reactor IO threads
  - Int8 quantized MLP TinyML intent classifier, zero heap allocation
  - FNV-1a ngram embedding, aligned with offline training script
  - Hybrid-score KB retrieval: combine vector cosine + lexical overlap + title match
  - Tiered fallback routing: rule handler → KB retrieval → intent model → static fallback reply

- **Test & Tooling**
  - Transport layer test: socketpair based framing test, no server required
  - AI self-test suite: 17 assertions for embedding, retrieval, inference
  - Offline training script: train & export quantized model header directly

## Project Layout

```
├── README.md
├── src
│   ├── core        # Core utilities: logging, fixed-block memory pool
│   ├── protocol    # Binary packet header, TCP stream state-machine parser; handles packet concatenation & fragmentation
│   ├── net         # Reactor event loop, TCP connection wrapper, master‑worker, top-level service context
│   ├── session     # Session management, conversation history linked list, session expiration & reclamation
│   ├── dispatch    # Command dispatcher, lookup table routing for business handlers
│   ├── ai          # Local AI inference subsystem: embedding, KB retrieval, intent classifier & inference pool
│   ├── server      # Server entry point, main()
│   └── client      # Demo synchronous client, reuses parser for response decoding
├── tests           # Test suites: transport test, AI self-test
└── tools           # Auxiliary scripts & utilities
```

## Build & Run

```bash
# Build server, client and test binaries
bash build.sh

# Run server
./minimsgsvr

# Run client, connect to local server
./minimsgcli 127.0.0.1 8888
```

## AI Pipeline Overview

```
Client -> TCP stream -> Parser -> Dispatch
    -> CMD_AI_TEXT -> enqueue to infer_pool
        -> embedding -> kb retrieval -> tinyml intent classify -> tiered reply
    -> stream chunked reply (CMD_AI_STREAM) back to client
```

All AI computation runs inside worker threads, reactor only handles IO and dispatch.

## Protocol Brief

- Custom binary packet header, `cmd` field is uint8_t
- `CMD_AI_TEXT`: AI chat request
- `CMD_AI_STREAM`: segmented streaming reply
- `CMD_AI_META`: inference metadata (latency, intent score etc.)
- `CMD_ERR`: error notification

## Development Notes

- Target: Linux, ready for embedded deployment (RK3588, etc.)
- Commit convention: follow Conventional Commits
  - `fix`: stability / crash / race bugfix
  - `feat`: new capability
  - `refactor`: internal rewrite without behaviour change
  - `chore`: build script, docs, config, no runtime change
- Bisect guarantee: every commit in main branch compiles and passes its own scope test


## License

This project is [MIT](https://choosealicense.com/licenses/mit/) licensed.