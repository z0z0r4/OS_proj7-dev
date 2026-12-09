export const layerMeta = {
  user: { label: '用户态', tone: 'green' },
  trap: { label: '陷阱边界', tone: 'amber' },
  syscall: { label: '系统调用', tone: 'blue' },
  file: { label: '文件对象', tone: 'cyan' },
  vfs: { label: 'VFS 分发', tone: 'orange' },
  fs: { label: '文件系统', tone: 'violet' },
  block: { label: '块与 HAL', tone: 'red' },
};

const node = (id, layer, title, fn, file, symbol, role, params = [], variables = []) => ({
  id, layer, title, fn, file, symbol, line: 0, role, params, variables,
});

const param = (name, type, meaning, value = '') => ({ name, type, meaning, value });

const commonEntry = (program, source, args) => [
  node('user', 'user', `${program} 用户程序`, 'main(int argc, char *argv[])', source, 'main',
    `解析 shell 传入的参数并发起文件系统调用。本次命令是“${args.raw || program}”。`, [
      param('argc', 'int', '参数个数，包含程序名本身', String(args.tokens.length)),
      param('argv', 'char **', '参数字符串指针数组，位于用户地址空间', args.tokens.join(' · ')),
    ]),
  node('ecall', 'trap', '进入内核', 'ecall → uservec → usertrap()', 'src/kernel/trampoline.S', 'uservec',
    'RISC-V 使用 ecall 从用户态进入内核；LoongArch64 使用对应 syscall 异常入口。HAL 以上的文件系统语义保持一致。', [
      param('a7 / syscall no.', 'register', '系统调用号，决定内核调用哪个 sys_* 函数'),
      param('a0-a5', 'register', '系统调用参数寄存器；地址值此时仍是用户虚拟地址'),
    ]),
  node('dispatch', 'syscall', '系统调用分派', 'syscall(void)', 'src/kernel/syscall.c', 'syscall',
    '从陷阱帧取得系统调用号，在 syscalls[] 表中找到处理函数（IPC / 进程管理等纯内核原语），并把返回值写回用户寄存器。', [
      param('num', 'int', '从 trapframe 读取的系统调用号'),
      param('p->trapframe->a0', 'uint64', '处理完成后保存返回值的位置'),
    ]),
];

const backendFor = (target, state) => {
  const absolute = resolvePath(state.cwd, target || '.');
  if (state.mounts.ext2 && (absolute === state.mounts.ext2 || absolute.startsWith(`${state.mounts.ext2}/`)))
    return { type: 'ext2', label: 'ext2', lookup: 'handle_lookup(req)', file: 'src/user/ext2d.c', symbol: 'handle_lookup' };
  if (state.mounts.fat32 && (absolute === state.mounts.fat32 || absolute.startsWith(`${state.mounts.fat32}/`)))
    return { type: 'fat32', label: 'FAT32', lookup: 'handle_lookup(req)', file: 'src/user/fat32d.c', symbol: 'handle_lookup' };
  return { type: 'xv6', label: 'xv6', lookup: 'handle_lookup(req)', file: 'src/user/xv6fsd.c', symbol: 'handle_lookup' };
};

export function resolvePath(cwd, target = '.') {
  const raw = target.startsWith('/') ? target : `${cwd}/${target}`;
  const parts = [];
  for (const item of raw.split('/')) {
    if (!item || item === '.') continue;
    if (item === '..') parts.pop();
    else parts.push(item);
  }
  return `/${parts.join('/')}`;
}

function pathNodes(target, state, backend, parent = false) {
  const absolute = resolvePath(state.cwd, target);
  return [
    node('path', 'vfs', parent ? '解析父目录' : '解析路径',
      parent ? 'vfs_nameiparent(pid, path, name)' : 'vfs_namei(pid, path)',
      'src/user/vfsd.c', parent ? 'vfs_nameiparent' : 'vfs_namei',
      `由用户态 vfsd 将路径“${target}”逐分量解析。本次是${target.startsWith('/') ? '绝对路径，从根挂载点开始' : `相对路径，从 cwd=${state.cwd} 开始`}。`, [
        param('path', 'char *', '待解析路径字符串；经 IPC Grant 复制到 vfsd', target),
        param('name', 'char[DIRSIZ]', parent ? '输出最后一级名字' : 'namex_ext() 内部暂存当前路径分量'),
      ], [
        { name: 'absolute path', meaning: '规范化后的目标路径', value: absolute },
        { name: 'vp', meaning: '当前正在解析的目录 vnode 指针', value: target.startsWith('/') ? 'vfs_root()' : 'proc->cwd' },
      ]),
    node('lookup', 'vfs', `${backend.label} 目录查找`, `FS_OP_LOOKUP → ${backend.lookup}`, backend.file, backend.symbol,
      `vfsd 通过 fs_abi IPC 调用 ${backend.label} 用户态服务，将路径分量名称转换为目标 inode 元数据。`, [
        param('dir_inum', 'uint', '当前目录在后端服务中的 inode 编号'),
        param('name', 'char *', '当前路径分量名称'),
      ]),
  ];
}

function readTrace(args, state, program = 'cat') {
  const target = args.tokens[1] || '.';
  const backend = backendFor(target, state);
  const backendRead = {
    xv6: { fn: 'handle_read_common()', file: 'src/user/xv6fsd.c', symbol: 'handle_read_common' },
    ext2: { fn: 'handle_read_common()', file: 'src/user/ext2d.c', symbol: 'handle_read_common' },
    fat32: { fn: 'handle_read_common()', file: 'src/user/fat32d.c', symbol: 'handle_read_common' },
  }[backend.type];
  const blockFn = backend.type === 'xv6'
    ? 'bmap() → bcache_read()'
    : backend.type === 'fat32' ? 'FAT 链 → bcache_read_bytes()' : 'bcache_read_bytes()';
  const blockSymbol = backend.type === 'xv6' ? 'bcache_read' : 'bcache_read_bytes';
  return [
    ...commonEntry(program, `src/user/${program}.c`, args),
    ...pathNodes(target, state, backend),
    node('open', 'syscall', 'IPC 打开文件', 'open() → VFS_OP_OPEN', 'src/user/ulib.c', 'open',
      '用户态 ulib 将路径通过随调用 Grant 发送至 vfsd，由 handle_open() 建立打开文件对象与 fd 映射。', [
        param('path', 'char *', '用户提供的路径', target),
        param('omode', 'int', '打开方式；读取通常为 O_RDONLY', 'O_RDONLY'),
      ]),
    node('fd', 'file', '文件描述符映射', 'fd → vfs_proc.ofile[fd] → struct vfs_file', 'src/user/vfsd.c', 'vfs_file',
      '用户只持有整数 fd；vfsd 维护的 struct vfs_file 保存可读权限、共享偏移 off 和 vnode 指针 vp。', [
        param('fd', 'int', '当前进程文件描述符表的下标'),
        param('vf->off', 'uint', '当前读取偏移，每次成功读取后增加'),
        param('vf->vp', 'struct vnode *', `指向 ${backend.label} 文件的内存 vnode`),
      ]),
    node('read', 'file', '统一读取入口', 'read() → vfsd::handle_read()', 'src/user/vfsd.c', 'handle_read',
      'vfsd 检查可读权限并按分块从对应文件系统服务读取数据，成功后推进共享文件偏移。', [
        param('fd', 'int', '进程打开文件描述符'),
        param('n', 'int', '本轮最多读取的字节数'),
      ]),
    node('vfsread', 'vfs', `${backend.label} 读分发`, `FS_OP_READ → ${backendRead.fn}`, 'src/user/vfsd.c', 'handle_read',
      `vfsd 通过统一 fs_abi IPC 调用 ${backend.label} 服务进程，上层 read() 接口和偏移语义保持不变。`, [
        param('vp', 'struct vnode *', `所属文件系统为 ${backend.label}`),
        param('off', 'uint', '本次读取的文件字节偏移'),
        param('n', 'uint', '请求读取字节数'),
      ]),
    node('fsread', 'fs', `${backend.label} 文件读取`, backendRead.fn, backendRead.file, backendRead.symbol,
      `${backend.label} 独立服务解释自己的 inode 和块映射格式，将文件偏移转换为逻辑块位置。`),
    node('block', 'block', '用户态块缓存读取', blockFn, 'src/user/bcache.c', blockSymbol,
      `${backend.label} 私有 bcache 命中时直接返回内存缓存块，未命中时向 virtio_diskd 发起 BLK_OP_READ IPC。`, [
        param('vol_badge', 'uint64', '不可伪造的分区能力 badge', backend.type === 'xv6' ? 'BLK_VOL_XV6' : backend.type === 'ext2' ? 'BLK_VOL_EXT2' : 'BLK_VOL_FAT32'),
        param('blockno', 'uint', '分区内块号'),
      ]),
    node('hal', 'block', '用户态块驱动 I/O', 'BLK_OP_READ → handle_io_req()', 'src/user/virtio_diskd.c', 'handle_io_req',
      '仅在私有 bcache 未命中时进入无缓存块驱动 virtio_diskd；自动适配 RISC-V VirtIO-MMIO 与 LoongArch VirtIO-PCI。'),
    node('copyout', 'syscall', '跨地址空间授权拷贝', 'ipc_grant_write() → sys_ipc_grant_copy()', 'src/kernel/ipc.c', 'sys_ipc_grant_copy',
      '内核按随调用 Grant 校验权限与 COW 页表，直接将读取结果拷贝至调用方用户缓冲区。', [
        param('rcvid', 'uint64', '当前在飞 IPC 请求句柄'),
        param('slot', 'int', '调用方授权 Grant 槽位'),
        param('len', 'uint64', '本轮复制字节数'),
      ]),
  ];
}

function lsTrace(args, state) {
  const trace = readTrace(args, state, 'ls');
  trace[0].role = '解析可选目录参数；随后调用 open/read/fstat，把目录文件中的目录项格式化输出。';
  trace.splice(-1, 0, node('dirent', 'fs', '遍历目录项', 'read(fd, &de, sizeof(de)) → stat(path, &st)', 'src/user/ls.c', 'ls',
    '目录也是文件。ls 逐项读取 struct dirent，其中 name 是名字、inum 是 inode 编号，再读取元数据后输出。', [
      param('de', 'struct dirent', '当前目录项，保存 name 与 inum'),
      param('st', 'struct stat', '目标类型、inode 编号、链接数与大小'),
    ]));
  return trace;
}

function writeTrace(args, state) {
  const redirect = args.tokens.indexOf('>');
  const target = redirect >= 0 ? args.tokens[redirect + 1] : '';
  if (!target) {
    return [
      ...commonEntry('echo', 'src/user/echo.c', args),
      node('write', 'syscall', '写标准输出', 'write(1, text, len)', 'src/user/ulib.c', 'write',
        'fd=1 通常指向 console 设备，因此经 vfsd 分派到用户态控制台服务，而不是文件系统数据块。', [
          param('fd', 'int', '文件描述符；1 是标准输出', '1'),
          param('buf', 'char *', '待输出字符串的用户虚拟地址', args.tokens.slice(1).join(' ')),
          param('n', 'int', '字符串字节数'),
        ]),
      node('console', 'block', '用户态控制台与串口输出', 'consoled::handle_write() → uartd::handle_write()', 'src/user/consoled.c', 'handle_write',
        'vfsd 识别 VF_CONSOLE 后经 IPC 转发至 consoled，再由独占 16550A MMIO 的 uartd 输出到串口。'),
    ];
  }
  const backend = backendFor(target, state);
  const backendWrite = {
    xv6: { fn: 'handle_write()', file: 'src/user/xv6fsd.c', symbol: 'handle_write' },
    ext2: { fn: 'handle_write()', file: 'src/user/ext2d.c', symbol: 'handle_write' },
    fat32: { fn: 'handle_write()', file: 'src/user/fat32d.c', symbol: 'handle_write' },
  }[backend.type];
  const blockWrite = backend.type === 'xv6' ? {
    fn: 'xv6_log_write() → bcache_write()', file: 'src/user/xv6fs_log.c', symbol: 'xv6_log_write',
  } : {
    fn: 'bcache_write_bytes()', file: 'src/user/bcache.c', symbol: 'bcache_write_bytes',
  };
  const createSymbol = backend.type === 'xv6' ? 'handle_create_common' : 'handle_create';
  return [
    ...commonEntry('echo', 'src/user/echo.c', args),
    ...pathNodes(target, state, backend, true),
    node('create', 'syscall', '打开或创建目标', 'open() → vfsd::handle_open()', 'src/user/vfsd.c', 'handle_open',
      'shell 先按 O_CREATE|O_WRONLY 打开重定向目标；若不存在，由目标父目录所属用户态文件系统服务创建文件。', [
        param('path', 'char *', '重定向目标路径', target),
        param('omode', 'int', '打开模式位组合', 'O_CREATE | O_WRONLY'),
      ]),
    node('vcreate', 'vfs', `${backend.label} 创建`, `FS_OP_CREATE → ${createSymbol}()`, backend.file, createSymbol,
      `通过 fs_abi IPC 在 ${backend.label} 服务中建立目录项和文件元数据。`, [
        param('dir_inum', 'uint', '目标文件的父目录 inode 编号'),
        param('name', 'char *', '新文件末级名称', target.split('/').pop()),
        param('type', 'short', '新 inode 类型', 'T_FILE'),
      ]),
    node('write', 'file', '统一写入入口', 'write() → vfsd::handle_write()', 'src/user/vfsd.c', 'handle_write',
      '按缓冲块拆分写入；每一段通过 IPC 调用后端服务并推进 vf->off。', [
        param('fd', 'int', '打开文件描述符'),
        param('n', 'int', '待写入字节数'),
      ]),
    node('vwrite', 'vfs', `${backend.label} 写分发`, `FS_OP_WRITE → ${backendWrite.fn}`, 'src/user/vfsd.c', 'handle_write',
      `vfsd 经 fs_abi 进入 ${backend.label} 服务进程，保持 write() 用户接口不变。`),
    node('fswrite', 'fs', `${backend.label} 文件写入`, backendWrite.fn, backendWrite.file, backendWrite.symbol,
      `${backend.label} 后端更新文件数据、大小和自己的磁盘元数据。`),
    node('blockwrite', 'block', '写回用户态块缓存', blockWrite.fn, blockWrite.file, blockWrite.symbol,
      backend.type === 'xv6'
        ? 'xv6fsd 修改先写入用户态 WAL 重做日志；提交事务后再写回归属块。'
        : `${backend.label} 通过私有 bcache 修改缓存块并写回至 virtio_diskd。`),
    node('hal', 'block', '提交到用户态块驱动', 'BLK_OP_WRITE → handle_io_req()', 'src/user/virtio_diskd.c', 'handle_io_req',
      'virtio_diskd 根据不可伪造的分区 badge 执行扇区换算与越界检查，再经 VirtIO-MMIO / VirtIO-PCI 落盘。', [
        param('vol_badge', 'uint64', '分区能力标识'),
        param('op', 'uint64', 'BLK_OP_WRITE', '1'),
      ]),
  ];
}

function mountTrace(args, state) {
  const type = args.tokens[1] || 'ext2';
  const target = args.tokens[2] || '/mnt';
  const dev = type === 'fat32' ? '3' : '2';
  const fsFile = type === 'fat32' ? 'src/user/fat32d.c' : 'src/user/ext2d.c';
  return [
    ...commonEntry('mount', 'src/user/mount.c', args),
    node('sysmount', 'syscall', 'IPC 挂载请求', 'mount() → VFS_OP_MOUNT', 'src/user/ulib.c', 'mount',
      '用户态 ulib 通过双槽 Grant 将文件系统类型与挂载路径发送至 vfsd。', [
        param('fstype', 'char[16]', '文件系统类型字符串', type),
        param('path', 'char[MAXPATH]', '挂载目标目录路径', target),
        param('dev', 'int', '块设备编号', dev),
      ]),
    ...pathNodes(target, state, backendFor(target, state)),
    node('vfsMount', 'vfs', '建立挂载关系', 'vfs_do_mount(pid, fstype, path, dev)', 'src/user/vfsd.c', 'vfs_do_mount',
      '验证目标存在且为目录，拒绝重复挂载，从 mtable 中分配表项，并记录 mountpoint、parent 与后端 root。', [
        param('fstype', 'char *', '后端名称', type),
        param('path', 'char *', '父文件系统中的挂载点', target),
        param('dev', 'int', '后端读取的设备编号', dev),
      ]),
    node('mtable', 'vfs', '更新用户态挂载表', 'struct mount', 'src/user/vfsd.c', 'mount',
      `建立“${target} 的 xv6 vnode → ${type} 根 vnode”的映射。之后 namex_ext() 遇到该 vnode 就切换文件系统服务。`, [
        param('mountpoint', 'struct vnode *', '父文件系统中的挂载点 vnode'),
        param('parent', 'struct vnode *', '挂载点的父目录，用于处理挂载根的 ..'),
        param('root', 'struct vnode *', `被挂载 ${type} 的根 vnode`),
      ]),
    node('fsmount', 'fs', `初始化 ${type} 服务`, 'FS_OP_MOUNT → handle_mount()', fsFile, 'handle_mount',
      `读取并验证 ${type} 超级块，初始化独立服务状态，返回根 inode 元数据给 vfsd。`, [
        param('dev', 'int', '卷设备编号', dev),
      ]),
    node('hal', 'block', '读取文件系统镜像', 'bcache_read_bytes() → BLK_OP_READ', 'src/user/virtio_diskd.c', 'handle_io_req',
      `由 ${type} 服务向 virtio_diskd 读取分区超级块；virtio_diskd 屏蔽 RISC-V VirtIO-MMIO 与 LoongArch VirtIO-PCI 差异。`),
  ];
}

function umountTrace(args, state) {
  const target = args.tokens[1] || '/mnt';
  const backend = backendFor(target, state);
  const backendUnmount = backend.type === 'fat32'
    ? ['handle_unmount(req)', 'src/user/fat32d.c', 'handle_unmount']
    : backend.type === 'ext2'
      ? ['handle_unmount(req)', 'src/user/ext2d.c', 'handle_unmount']
      : ['FS_OP_UNMOUNT', 'src/user/xv6fsd.c', 'FS_OP_UNMOUNT'];
  return [
    ...commonEntry('umount', 'src/user/umount.c', args),
    node('sysumount', 'syscall', 'IPC 卸载请求', 'umount() → VFS_OP_UMOUNT', 'src/user/ulib.c', 'umount',
      '用户态 ulib 通过 Grant 将挂载点路径发送至 vfsd::handle_umount()。', [
        param('path', 'char[MAXPATH]', '要解除挂载的目录路径', target),
      ]),
    node('vfsumount', 'vfs', '冻结并检查挂载实例', 'vfs_do_umount(pid, path)', 'src/user/vfsd.c', 'vfs_do_umount',
      '将表项切换为 MOUNT_UNMOUNTING，阻止新的路径进入；若仍有打开文件或 cwd 引用，则触发排空预算并拒绝卸载。', [
        param('path', 'char *', '父文件系统中的挂载点路径', target),
        param('mnt->state', 'enum mount_state', '挂载生命周期状态', 'MOUNTED → MOUNT_UNMOUNTING'),
      ]),
    node('busy', 'vfs', '检查是否仍被使用', 'vfs_mount_busy(mnt)', 'src/user/vfsd.c', 'vfs_mount_busy',
      '扫描 vnode 引用、打开文件表与进程 cwd；忙挂载不能解除，防止释放仍在使用的后端状态。'),
    node('fsumount', 'fs', `清理 ${backend.label} 后端`, backendUnmount[0], backendUnmount[1], backendUnmount[2],
      '后端刷回缓存并释放挂载状态；随后 vfsd 清空挂载表项并释放 mountpoint、parent 与 root 引用。'),
  ];
}

function mutationTrace(args, state, kind) {
  const target = kind === 'link' ? args.tokens[2] : args.tokens[1];
  const backend = backendFor(target || '.', state);
  const config = {
    mkdir: ['mkdir', 'handle_mkdir(req)', 'handle_mkdir', 'FS_OP_CREATE', '创建目录'],
    rm: ['rm', 'handle_unlink(req)', 'handle_unlink', 'FS_OP_UNLINK', '删除目录项'],
    link: ['ln', 'handle_link(req)', 'handle_link', 'FS_OP_LINK', '建立硬链接'],
    cd: ['sh', 'handle_chdir(req)', 'handle_chdir', 'FS_OP_LOOKUP', '切换工作目录'],
  }[kind];
  const backendOps = {
    ext2: {
      mkdir: ['handle_create()', 'src/user/ext2d.c', 'handle_create'],
      rm: ['handle_unlink()', 'src/user/ext2d.c', 'handle_unlink'],
      link: ['handle_link()', 'src/user/ext2d.c', 'handle_link'],
      cd: ['handle_lookup()', 'src/user/ext2d.c', 'handle_lookup'],
    },
    fat32: {
      mkdir: ['handle_create()', 'src/user/fat32d.c', 'handle_create'],
      rm: ['handle_unlink()', 'src/user/fat32d.c', 'handle_unlink'],
      link: ['FS_OP_LINK (unsupported)', 'src/user/fat32d.c', 'FS_OP_LINK'],
      cd: ['handle_lookup()', 'src/user/fat32d.c', 'handle_lookup'],
    },
    xv6: {
      mkdir: ['handle_create_common()', 'src/user/xv6fsd.c', 'handle_create_common'],
      rm: ['handle_unlink()', 'src/user/xv6fsd.c', 'handle_unlink'],
      link: ['handle_link()', 'src/user/xv6fsd.c', 'handle_link'],
      cd: ['handle_lookup()', 'src/user/xv6fsd.c', 'handle_lookup'],
    },
  }[backend.type][kind];
  return [
    ...commonEntry(config[0], `src/user/${config[0]}.c`, args),
    ...pathNodes(target || '.', state, backend, kind !== 'cd'),
    node('sysop', 'syscall', config[4], config[1], 'src/user/vfsd.c', config[2],
      `vfsd 处理用户参数与挂载/权限语义检查，再经 fs_abi 将操作交给路径所属的 ${backend.label} 服务。`, [
        param('path', 'char *', '目标路径', target || '.'),
      ]),
    node('vop', 'vfs', `${backend.label} IPC 操作分发`, config[3], 'src/user/vfsd.c', config[2],
      kind === 'link'
        ? '要求源 vnode 与目标父目录的 fstype、dev 相同；FAT32 后端明确返回 -1。'
        : `通过统一 fs_abi IPC 调用 ${backend.label} 服务进程，保持 VFS 与具体磁盘格式彻底解耦。`),
    node('backend', 'fs', `${backend.label} 更新`, backendOps[0], backendOps[1], backendOps[2],
      kind === 'rm'
        ? '删除目录项并递减链接数；若文件仍打开，nlookup 引用计数保证数据延迟到最后一次 close/FORGET 后释放。挂载点在 vfsd 侧被拒绝删除。'
        : `${backend.label} 按自身目录和元数据格式完成操作。`),
  ];
}

function genericTrace(args) {
  return [
    ...commonEntry(args.tokens[0] || 'sh', 'src/user/sh.c', args),
    node('fork', 'user', 'shell 创建子进程', 'fork() → exec(program, argv)', 'src/user/sh.c', 'runcmd',
      'shell 用 fork 创建子进程，再由 exec 按程序名加载用户 ELF；父 shell 调用 wait 等待。'),
    node('exec', 'syscall', '加载用户程序', 'sys_exec() → kexec(path, argv)', 'src/kernel/exec.c', 'kexec',
      '内核通过抽象 ELF 字节流（initramfs 或 exec_bind 到 vfsd）读取 ELF 段，建立新用户页表并从 main() 开始运行。'),
  ];
}

export function parseCommand(raw, state) {
  const tokens = raw.trim().match(/(?:[^\s"']+|"[^"]*"|'[^']*')+/g)?.map((item) => item.replace(/^['"]|['"]$/g, '')) || [];
  return { raw: raw.trim(), tokens };
}

function commandTarget(args) {
  const command = args.tokens[0];
  if (command === 'mount') return args.tokens[2] || '.';
  if (command === 'ln') return args.tokens[2] || args.tokens[1] || '.';
  if (command === 'echo') {
    const redirect = args.tokens.indexOf('>');
    return redirect >= 0 ? args.tokens[redirect + 1] || '.' : '.';
  }
  return args.tokens[1] || '.';
}

export function traceCommand(raw, state, result = null) {
  const args = parseCommand(raw, state);
  const command = args.tokens[0] || 'sh';
  let nodes;
  if (command === 'ls') nodes = lsTrace(args, state);
  else if (command === 'cat') nodes = readTrace(args, state);
  else if (command === 'echo') nodes = writeTrace(args, state);
  else if (command === 'mount') nodes = mountTrace(args, state);
  else if (command === 'umount') nodes = umountTrace(args, state);
  else if (command === 'mkdir') nodes = mutationTrace(args, state, 'mkdir');
  else if (command === 'rm') nodes = mutationTrace(args, state, 'rm');
  else if (command === 'ln') nodes = mutationTrace(args, state, 'link');
  else if (command === 'cd') nodes = mutationTrace(args, state, 'cd');
  else nodes = genericTrace(args);

  const targetBackend = backendFor(commandTarget(args), state);
  const resultBackend = { xv6: 'xv6', ext2: 'ext2', fat32: 'FAT32' }[result?.backend];
  const backend = command === 'mount'
    ? ({ ext2: 'ext2', fat32: 'FAT32' }[args.tokens[1]] || targetBackend.label)
    : command === 'umount' ? targetBackend.label : resultBackend || targetBackend.label;

  return {
    command,
    raw: args.raw || '等待命令',
    nodes,
    backend,
    status: result ? (result.success ? 'success' : 'error') : 'inferred',
    analysis: 'rule',
    analysisNote: '确定性规则链',
  };
}

export function updateTeachingState(raw, state, result = null) {
  const args = parseCommand(raw, state);
  const next = { ...state, mounts: { ...state.mounts } };
  if (result) {
    if (!result.success) return next;
    next.cwd = result.cwd || state.cwd;
    next.mounts = { ext2: '', fat32: '' };
    for (const [path, type] of Object.entries(result.mounts || {})) {
      if (type === 'ext2' || type === 'fat32') next.mounts[type] = path;
    }
    return next;
  }
  if (args.tokens[0] === 'cd') next.cwd = resolvePath(state.cwd, args.tokens[1] || '/');
  if (args.tokens[0] === 'mount' && args.tokens[2]) {
    if (args.tokens[1] === 'ext2') next.mounts.ext2 = resolvePath(state.cwd, args.tokens[2]);
    if (args.tokens[1] === 'fat32') next.mounts.fat32 = resolvePath(state.cwd, args.tokens[2]);
  }
  if (args.tokens[0] === 'umount' && args.tokens[1]) {
    const target = resolvePath(state.cwd, args.tokens[1]);
    if (next.mounts.ext2 === target) next.mounts.ext2 = '';
    if (next.mounts.fat32 === target) next.mounts.fat32 = '';
  }
  return next;
}

export const examples = [
  { label: '查看 xv6 根目录', command: 'ls /' },
  { label: '挂载 ext2', command: 'mkdir /mnt\nmount ext2 /mnt' },
  { label: '读取 ext2 文件', command: 'cat /mnt/hello' },
  { label: '挂载 FAT32', command: 'mkdir /fat\nmount fat32 /fat' },
  { label: '跨挂载返回', command: 'ls /mnt/..' },
  { label: '写入文件', command: 'echo vfs-lab > /mnt/note' },
  { label: '解除 ext2 挂载', command: 'umount /mnt' },
  { label: 'FAT32 链接拒绝', command: 'ln /fat/HELLO.TXT /fat/LINK.TXT' },
];
