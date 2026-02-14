#!/bin/bash
# Minimal build script for gRPC client

set -e
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
cd "$SCRIPT_DIR"

echo "=== Building Minimal gRPC Client ==="

# 1. Generate C++ code from .proto
echo "1. Generating C++ protobuf files..."

# 优先使用系统工具，避免 conda 环境中的 protoc/grpc_cpp_plugin 版本不匹配
if [ -x "/usr/bin/protoc" ]; then
    PROTOC_BIN="/usr/bin/protoc"
else
    PROTOC_BIN="$(command -v protoc 2>/dev/null || true)"
fi

if [ -z "$PROTOC_BIN" ]; then
    echo "ERROR: protoc not found!"
    echo "Please install protobuf tools:"
    echo "  sudo apt-get install protobuf-compiler protobuf-compiler-grpc"
    exit 1
fi

if [ -x "/usr/bin/grpc_cpp_plugin" ]; then
    GRPC_PLUGIN="/usr/bin/grpc_cpp_plugin"
else
    GRPC_PLUGIN="$(command -v grpc_cpp_plugin 2>/dev/null || true)"
fi

if [ -z "$GRPC_PLUGIN" ]; then
    # 尝试其他常见位置
    if [ -f "/usr/local/bin/grpc_cpp_plugin" ]; then
        GRPC_PLUGIN="/usr/local/bin/grpc_cpp_plugin"
    else
        echo "ERROR: grpc_cpp_plugin not found!"
        echo "Please install gRPC development tools:"
        echo "  sudo apt-get install libgrpc++-dev protobuf-compiler-grpc"
        echo "  OR build gRPC from source"
        exit 1
    fi
fi

echo "Using protoc: $PROTOC_BIN"
echo "Using grpc_cpp_plugin: $GRPC_PLUGIN"

if [ -f "./mujoco_service.proto" ]; then
    PROTO_DIR="."
    PROTO_FILE="mujoco_service.proto"
elif [ -f "../code/proto/mujoco_service.proto" ]; then
    PROTO_DIR="../code/proto"
    PROTO_FILE="mujoco_service.proto"
else
    echo "ERROR: mujoco_service.proto not found in ./ or ../code/proto/"
    exit 1
fi

"$PROTOC_BIN" -I"$PROTO_DIR" \
       --cpp_out=. \
       --grpc_out=. \
       --plugin=protoc-gen-grpc="$GRPC_PLUGIN" \
       "$PROTO_FILE"

# 2. Compile C++ client
echo "2. Compiling C++ client..."
g++ -std=c++17 \
    grpc_client_minimal.cpp \
    mujoco_service.pb.cc \
    mujoco_service.grpc.pb.cc \
    -o grpc_client_minimal \
    -I/usr/local/include \
    -I. \
    -L/usr/local/lib \
    -lgrpc++ \
    -lprotobuf \
    -lpthread

echo ""
echo "=== Build Complete ==="
echo "Run: ./grpc_client_minimal"
