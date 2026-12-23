# xv6 VFS + HAL 项目开发/CI 环境
# 多阶段构建：
#   - toolchain：纯工具链 + QEMU 基础镜像，用于 GHCR 托管与 GitHub Actions container 运行
#   - dev（默认）：在 toolchain 基础上补充 gdb-multiarch 并预构建双架构内核与磁盘镜像
FROM ubuntu:24.04 AS toolchain

ENV DEBIAN_FRONTEND=noninteractive
ENV PATH="/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin"

# 构建与测试依赖：
#   make/gcc/python3/perl/bc/expect/cpio - 构建系统、initramfs 打包与测试驱动
#   procps                               - ps，供 src/test-xv6.py 清理 QEMU 进程组
#   e2fsprogs                            - mkfs.ext2 / debugfs，制作 ext2 测试镜像
#   gcc-riscv64-linux-gnu                - RISC-V 交叉工具链
#   gcc-14-loongarch64-linux-gnu         - LoongArch64 交叉工具链（src/Makefile 支持 -gcc-14 后缀回退）
#   qemu-system-misc / qemu-utils        - qemu-system-riscv64 / qemu-system-loongarch64（QEMU 8.2 >= 7.2）
#   qemu-system-riscv                    - 新版发行版拆分出的 RISC-V 包（存在才装）
#   git / ca-certificates                - actions/checkout 与脚本查询 git commit
RUN apt-get update && apt-get install -y --no-install-recommends \
    make gcc libc6-dev python3 perl bc expect cpio procps \
    e2fsprogs \
    gcc-riscv64-linux-gnu \
    gcc-14-loongarch64-linux-gnu \
    qemu-system-misc qemu-utils \
    git ca-certificates \
    && (apt-get install -y --no-install-recommends qemu-system-riscv || true) \
    && rm -rf /var/lib/apt/lists/*

FROM toolchain AS dev

# 在 dev 阶段集成 Node.js 22 LTS（支持 amd64 / arm64），保持 CI 使用的 toolchain 阶段零变化
COPY --from=node:22-slim /usr/local/ /usr/local/

RUN apt-get update && apt-get install -y --no-install-recommends \
    gdb-multiarch \
    && rm -rf /var/lib/apt/lists/* \
    && node -v && npm -v

WORKDIR /xv6

# 只复制运行所需内容；构建产物与 web/node_modules 由 .dockerignore 排除
COPY Makefile ./
COPY src/ src/
COPY tests/ tests/

# 预构建：LoongArch64 与 RISC-V 双架构内核及 fs.img（产物隔离于 build/<arch>/，互不覆盖）。
RUN make -C src -j"$(nproc)" ARCH=loongarch kernel/kernel fs.img \
    && make -C src -j"$(nproc)" ARCH=riscv kernel/kernel fs.img

# 预安装并构建 Web 控制台（零内核污染，容器内一条命令即可启动浏览器访问）
COPY web/package.json web/package-lock.json web/
RUN npm --prefix web ci --no-audit --no-fund

COPY web/ web/
RUN npm --prefix web run build

ENV WEB_HOST=0.0.0.0
ENV WEB_PORT=4173
EXPOSE 4173

CMD ["bash"]
