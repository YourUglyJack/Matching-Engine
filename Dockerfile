# 复用本机已有的 Ubuntu 22.04 基础镜像，构建项目专用的 Linux 开发环境。
FROM ubuntu:22.04

# HTTP_PROXY / HTTPS_PROXY 等是 Docker 内置的构建参数，由 compose.yml 传入。
# RUN 中的 apt-get 可直接使用，无需额外声明 ARG 或设置持久的 ENV。
# host.docker.internal 指向 Mac 宿主机，代理服务须允许容器连接 15236 端口。
#
# 先通过 HTTP 安装根证书，再把 Ubuntu 软件源切换到 HTTPS 下载编译依赖。
# 仅在安装命令中关闭交互；清理软件包索引以减小镜像体积。
RUN apt-get -o Acquire::Retries=3 update \
    && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
        ca-certificates \
    && sed -i 's|http://|https://|g' "/etc/apt/sources.list" \
    && apt-get -o Acquire::Retries=3 update \
    && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
        build-essential \
        cmake \
        libgtest-dev \
    && rm -rf /var/lib/apt/lists/*

# 源码由 Compose 挂载，镜像只保存开发工具，不复制本机的构建产物。
WORKDIR /workspace
