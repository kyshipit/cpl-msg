#!/bin/bash
set -e

INCS="-Isrc"
SERVER_CFLAGS="-std=c11 -D_GNU_SOURCE -Wall -Wextra -g -DDEBUG"
CLIENT_CFLAGS="-std=c11 -D_GNU_SOURCE -Wall -Wextra -g"

AI_SRCS=(
src/ai/ai_backend.c
src/ai/embed.c
src/ai/infer_pool.c
src/ai/kb.c
src/ai/tinyml.c
)

SERVER_SRCS=(
src/server/main.c
src/core/log.c
src/core/mempool.c
src/protocol/packet.c
src/protocol/parser.c
src/net/reactor.c
src/net/tcp_conn.c
src/net/master_worker.c
src/net/service_ctx.c
src/session/session.c
src/dispatch/cmd_dispatch.c
${AI_SRCS[@]}
)

CLIENT_SRCS=(
src/client/client.c
src/core/log.c
src/core/mempool.c
src/protocol/packet.c
src/protocol/parser.c
src/net/reactor.c
src/net/tcp_conn.c
src/session/session.c
)

echo "build server ..."
gcc ${INCS} ${SERVER_CFLAGS} -o minimsgsvr "${SERVER_SRCS[@]}" -lpthread -lm

echo "build client ..."
gcc ${INCS} ${CLIENT_CFLAGS} -o minimsgcli "${CLIENT_SRCS[@]}" -lpthread -lm

echo "build done"