# 在 Mac 的仓库根目录执行这些目标；实际编译和测试由 Linux 容器完成。
# 例：make asan、make bench PROFILE=wide、make bash。
.DEFAULT_GOAL := help

COMPOSE := docker compose
SERVICE := exchange
V3_DIR := /workspace/learning-pack/lob-v3

# 可在命令行覆盖，例如 make asan JOBS=2，降低并行编译的内存占用。
JOBS ?= 4

# benchmark 默认使用固定种子 42、100 万请求、5 次吞吐测量和 10% 预热。
# PROFILE 可选 tight（价格集中）或 wide（价格分散）。
PROFILE ?= tight
ORDERS ?= 1000000
REPEAT ?= 5

# -w 指定容器内工作目录；-T 关闭伪终端，适合自动执行编译和测试。
# 交互式 bash 单独保留终端，不使用这里的 -T。
RUN_V3 = $(COMPOSE) exec -T -w "$(V3_DIR)" $(SERVICE)

.PHONY: help image compose bash build test asan release bench fuzz

help:
	@printf '%s\n' \
	  '所有命令均在 Mac 的仓库根目录执行：' \
	  '  make image               构建或更新开发镜像，代理由 Compose 自动传入' \
	  '  make compose             后台启动开发容器' \
	  '  make bash                进入容器中的 v3 目录' \
	  '  make build               配置并编译 v3 Debug' \
	  '  make test                编译并运行 v3 Debug 全部测试' \
	  '  make asan                编译并运行 v3 ASan/UBSan 全部测试' \
	  '  make release             配置并编译 v3 Release' \
	  '  make bench               Release 下运行 tight 消融实验' \
	  '  make bench PROFILE=wide  Release 下运行 wide 消融实验' \
	  '  make fuzz                Release 下对拍：200 个种子，每个 20000 步' \
	  '可选参数：JOBS=4、PROFILE=tight、ORDERS=1000000、REPEAT=5。'

# 首次准备环境或修改 Dockerfile 后使用；编译项目源码无需重建镜像。
image:
	$(COMPOSE) build $(SERVICE)

# 下方各目标通过依赖关系先启动容器，无需每次手动执行 make compose。
compose:
	$(COMPOSE) up -d $(SERVICE)

# 打开交互式终端，退出 bash 后开发容器仍然保持运行。
bash: compose
	$(COMPOSE) exec -w "$(V3_DIR)" $(SERVICE) bash

# 每种配置使用独立的 build-linux-* 目录，避免混用 Mac 和 Linux 的 CMake 缓存。
# Make 会在任一命令失败时停止，不会在编译失败后继续运行测试。
build: compose
	$(RUN_V3) cmake -B "build-linux-debug" -DCMAKE_BUILD_TYPE=Debug -DLOB_SANITIZE=OFF
	$(RUN_V3) cmake --build "build-linux-debug" -j "$(JOBS)"

test: build
	$(RUN_V3) ctest --test-dir "build-linux-debug" --output-on-failure

# LOB_SANITIZE 同时开启 ASan 和 UBSan；这一配置的耗时不用作性能结果。
asan: compose
	$(RUN_V3) cmake -B "build-linux-asan" -DCMAKE_BUILD_TYPE=Debug -DLOB_SANITIZE=ON
	$(RUN_V3) cmake --build "build-linux-asan" -j "$(JOBS)"
	$(RUN_V3) ctest --test-dir "build-linux-asan" --output-on-failure

# 性能实验显式关闭 sanitizer，并使用 Release 编译优化。
release: compose
	$(RUN_V3) cmake -B "build-linux-rel" -DCMAKE_BUILD_TYPE=Release -DLOB_SANITIZE=OFF
	$(RUN_V3) cmake --build "build-linux-rel" -j "$(JOBS)"

# 消融序列共 7 个变体；程序会检查事件校验和，并打印吞吐、延迟分位数及分配次数。
bench: release
	$(RUN_V3) "./build-linux-rel/bench_engine" \
	  --profile "$(PROFILE)" --orders "$(ORDERS)" --seed 42 \
	  --repeat "$(REPEAT)" --warmup 0.1 --variants ablation --engine-clock steady

# 三个位置参数依次为：起始种子、种子数量、每个种子的请求步数。
fuzz: release
	$(RUN_V3) "./build-linux-rel/fuzz_compare" 1 200 20000
