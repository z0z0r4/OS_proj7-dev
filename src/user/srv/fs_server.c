// SPDX-License-Identifier: BSD-2-Clause
//
// Shared user-space filesystem daemon IPC server framework (fs_server).
//

#include "kernel/include/types.h"
#include "include/fs_param.h"
#include "kernel/include/ipc.h"
#include "abi/blk_abi.h"
#include "abi/fs_abi.h"
#include "user/lib/user.h"
#include "user/srv/fs_server.h"

_Static_assert(ROOTDEV == BLK_VOL_XV6, "ROOTDEV must match BLK_VOL_XV6");
_Static_assert(EXT2DEV == BLK_VOL_EXT2, "EXT2DEV must match BLK_VOL_EXT2");
_Static_assert(FAT32DEV == BLK_VOL_FAT32, "FAT32DEV must match BLK_VOL_FAT32");

uint
fs_dirent_pack(void *dst, uint64 ino, uint8 type,
               const char *name, uint namelen)
{
  if(namelen > FS_MAXNAME)
    namelen = FS_MAXNAME;
  uint reclen = FS_DIRENT_RECLEN(namelen);
  memset(dst, 0, reclen);
  struct fs_dirent *fde = (struct fs_dirent *)dst;
  fde->ino = ino;
  fde->reclen = (uint16)reclen;
  fde->type = type;
  fde->namelen = (uint8)namelen;
  memmove(fde->name, name, namelen);
  return reclen;
}

static void
reply_status(struct fs_server *srv, uint64 rcvid, int status)
{
  if(rcvid == 0)
    return;
  struct ipc_reply_msg rep;
  memset(&rep, 0, sizeof(rep));
  rep.status = status;
  ipc_loop_reply(&srv->loop, rcvid, &rep);
}

static void
reply_node(struct fs_server *srv, uint64 rcvid, const struct fs_node_info *ni)
{
  if(rcvid == 0)
    return;
  struct ipc_reply_msg rep;
  memset(&rep, 0, sizeof(rep));
  rep.status = FS_OK;
  rep.data[0] = ni->inum;
  rep.data[1] = (uint64)(ushort)ni->type;
  rep.data[2] = (uint64)(ushort)ni->major;
  rep.data[3] = (uint64)(ushort)ni->minor;
  ipc_loop_reply(&srv->loop, rcvid, &rep);
}

static void
reply_stat(struct fs_server *srv, uint64 rcvid, const struct fs_stat_info *st)
{
  if(rcvid == 0)
    return;
  struct ipc_reply_msg rep;
  memset(&rep, 0, sizeof(rep));
  rep.status = FS_OK;
  rep.data[0] = (uint64)(ushort)st->type;
  rep.data[1] = (uint64)(ushort)st->nlink;
  rep.data[2] = st->size;
  ipc_loop_reply(&srv->loop, rcvid, &rep);
}

static void
reply_read(struct fs_server *srv, uint64 rcvid, int status, uint next_off)
{
  if(rcvid == 0)
    return;
  struct ipc_reply_msg rep;
  memset(&rep, 0, sizeof(rep));
  rep.status = status;
  rep.data[0] = (uint64)next_off;
  ipc_loop_reply(&srv->loop, rcvid, &rep);
}

static int
is_dot_or_dotdot(const char *name, uint nlen)
{
  if(nlen == 1 && name[0] == '.')
    return 1;
  if(nlen == 2 && name[0] == '.' && name[1] == '.')
    return 1;
  return 0;
}

static int
read_name_grant(struct fs_server *srv, const struct ipc_request_msg *req,
                uint *len_out)
{
  uint32 glen = req->grant_len[0];
  if((req->grant_flags[0] & IPC_GRANT_R) == 0 ||
     glen == 0 || glen > FS_MAXNAME)
    return FS_ERR_INVAL;

  if(ipc_grant_read(req->rcvid, 0, srv->name_buf, 0, glen) != EIPC_OK)
    return FS_ERR_INVAL;

  for(uint32 i = 0; i < glen; i++){
    if(srv->name_buf[i] == '\0' || srv->name_buf[i] == '/')
      return FS_ERR_INVAL;
  }
  srv->name_buf[glen] = '\0';
  *len_out = glen;
  return FS_OK;
}

static int
check_session(const struct fs_server *srv, const struct ipc_request_msg *req)
{
  if(!srv->mounted)
    return FS_ERR_UNMOUNTED;
  if(req->badge == 0 || req->badge != srv->client_badge)
    return FS_ERR_INVAL;
  return FS_OK;
}

int
fs_server_query_blk(int blk_cap, uint64 expected_dev, uint64 *vol_blocks_out)
{
  if(blk_cap < 0 || vol_blocks_out == 0)
    return FS_ERR_INVAL;

  struct ipc_request_msg breq;
  struct ipc_reply_msg brep;
  memset(&breq, 0, sizeof(breq));
  memset(&brep, 0, sizeof(brep));
  breq.tag = BLK_OP_INFO;
  if(ipc_call(blk_cap, &breq, &brep) != EIPC_OK || brep.status < 0)
    return FS_ERR_IO;
  if(brep.data[1] != BLK_BSIZE || brep.data[3] != expected_dev)
    return FS_ERR_INVAL;

  *vol_blocks_out = brep.data[0];
  return FS_OK;
}

int
fs_server_init(struct fs_server *srv, int recv_cap, int blk_cap,
               const struct fs_ops *ops, void *ctx)
{
  if(srv == 0 || recv_cap < 0 || blk_cap < 0 || ops == 0 || ops->mount == 0)
    return -1;
  memset(srv, 0, sizeof(*srv));
  srv->recv_cap = recv_cap;
  srv->blk_cap = blk_cap;
  srv->pipe_cap = -1;
  int ep = ipc_ep_create();
  if(ep >= 0){
    srv->pipe_cap = ipc_cap_mint(ep, CAP_R, 0);
    ipc_close(ep);
  }
  srv->ops = ops;
  srv->ctx = ctx;
  ipc_loop_init(&srv->loop, recv_cap);
  return 0;
}

void
fs_server_attach_bcache(struct fs_server *srv, struct bcache *bc)
{
  if(srv == 0)
    return;
  srv->bc = bc;
  if(bc != 0)
    bcache_attach_async(bc, srv->recv_cap, srv->pipe_cap);
}

static int
fs_server_has_inflight(const struct fs_server *srv)
{
  return srv->nwaiters > 0 ||
         (srv->bc != 0 && bcache_inflight_count(srv->bc) > 0);
}

static int
fs_op_is_readonly_concurrent(uint64 tag)
{
  return tag == FS_OP_READ || tag == FS_OP_LOOKUP || tag == FS_OP_STAT;
}

static struct fs_waiter *
fs_alloc_waiter(struct fs_server *srv)
{
  for(int i = 0; i < FS_MAX_WAITERS; i++){
    if(!srv->waiters[i].active){
      memset(&srv->waiters[i], 0, sizeof(srv->waiters[i]));
      srv->waiters[i].active = 1;
      srv->nwaiters++;
      return &srv->waiters[i];
    }
  }
  return 0;
}

static void
fs_free_waiter(struct fs_server *srv, struct fs_waiter *w)
{
  if(w == 0 || !w->active)
    return;
  memset(w, 0, sizeof(*w));
  if(srv->nwaiters > 0)
    srv->nwaiters--;
}

static int
fs_enqueue_deferred(struct fs_server *srv, const struct ipc_request_msg *req)
{
  if(srv->def_cnt >= FS_MAX_DEFERRED)
    return -1;
  uint idx = (srv->def_head + srv->def_cnt) % FS_MAX_DEFERRED;
  srv->deferred[idx] = *req;
  srv->def_cnt++;
  return 0;
}

static void
dispatch_mount(struct fs_server *srv, const struct ipc_request_msg *req)
{
  if(req->badge == 0 || req->badge < srv->client_badge){
    reply_status(srv, req->rcvid, FS_ERR_INVAL);
    return;
  }

  if(srv->mounted){
    if(req->badge == srv->client_badge){
      // A single VFS session mounts this backend at most once.
      reply_status(srv, req->rcvid, FS_ERR_BUSY);
      return;
    }
    // Replacement vfsd session (strictly newer monotonic badge minted by init):
    // tear down old session state and reclaim any unlinked orphans before mount.
    if(srv->ops->teardown != 0)
      srv->ops->teardown(srv->ctx);
    srv->mounted = 0;
    srv->client_badge = req->badge;
  }

  uint64 vol_blocks = 0;
  int brc = fs_server_query_blk(srv->blk_cap, req->data[0], &vol_blocks);
  if(brc != FS_OK){
    reply_status(srv, req->rcvid, brc);
    return;
  }

  struct fs_node_info root;
  memset(&root, 0, sizeof(root));
  int rc = srv->ops->mount(srv->ctx, (uint)req->data[0], vol_blocks, &root);
  if(rc != FS_OK){
    reply_status(srv, req->rcvid, rc);
    return;
  }

  srv->mounted = 1;
  srv->client_badge = req->badge;
  reply_node(srv, req->rcvid, &root);
}

static void
dispatch_fsck(struct fs_server *srv, const struct ipc_request_msg *req)
{
  if(srv->ops->fsck == 0){
    reply_status(srv, req->rcvid, FS_ERR_NOSYS);
    return;
  }
  if(req->badge == 0 || req->badge < srv->client_badge){
    reply_status(srv, req->rcvid, FS_ERR_INVAL);
    return;
  }

  if(srv->mounted){
    if(req->badge == srv->client_badge){
      reply_status(srv, req->rcvid, FS_ERR_BUSY);
      return;
    }
    // Replacement vfsd session (strictly newer monotonic badge minted by init):
    // tear down stale session state before running offline fsck on the volume.
    if(srv->ops->teardown != 0)
      srv->ops->teardown(srv->ctx);
    srv->mounted = 0;
  }
  srv->client_badge = req->badge;

  uint64 vol_blocks = 0;
  int brc = fs_server_query_blk(srv->blk_cap, req->data[0], &vol_blocks);
  if(brc != FS_OK){
    reply_status(srv, req->rcvid, brc);
    return;
  }

  int rc = srv->ops->fsck(srv->ctx, (uint)req->data[0], vol_blocks);
  reply_status(srv, req->rcvid, rc);
}

static void
dispatch_read(struct fs_server *srv, const struct ipc_request_msg *req)
{
  if(req->data[1] > 0xffffffffULL || req->data[2] > 0x7fffffffULL){
    reply_status(srv, req->rcvid, FS_ERR_INVAL);
    return;
  }
  uint off = (uint)req->data[1];
  uint tot = 0;
  uint n = (uint)req->data[2];
  if(n > 0 && ((req->grant_flags[0] & IPC_GRANT_W) == 0 || req->grant_len[0] < n)){
    reply_status(srv, req->rcvid, FS_ERR_INVAL);
    return;
  }
  if(srv->ops->read == 0){
    reply_status(srv, req->rcvid, FS_ERR_NOSYS);
    return;
  }

  int rc = srv->ops->read(srv->ctx, req->rcvid, req->data[0], &off, &tot, n);
  if(rc == FS_ERR_AGAIN){
    struct fs_waiter *w = fs_alloc_waiter(srv);
    if(w == 0){
      reply_status(srv, req->rcvid, FS_ERR_BUSY);
      return;
    }
    w->rcvid = req->rcvid;
    w->tag = FS_OP_READ;
    w->badge = req->badge;
    w->inum = req->data[0];
    w->off = off;
    w->tot = tot;
    w->n = n;
    return;
  }

  if(rc < 0)
    reply_status(srv, req->rcvid, rc);
  else
    reply_read(srv, req->rcvid, rc, off);
}

static void
dispatch_readdir(struct fs_server *srv, const struct ipc_request_msg *req)
{
  if(req->data[1] > 0xffffffffULL || req->data[2] > 0x7fffffffULL){
    reply_status(srv, req->rcvid, FS_ERR_INVAL);
    return;
  }
  uint off = (uint)req->data[1];
  uint n = (uint)req->data[2];
  if(n > 0 && ((req->grant_flags[0] & IPC_GRANT_W) == 0 || req->grant_len[0] < n)){
    reply_status(srv, req->rcvid, FS_ERR_INVAL);
    return;
  }
  if(srv->ops->readdir == 0){
    reply_status(srv, req->rcvid, FS_ERR_NOSYS);
    return;
  }
  int rc = srv->ops->readdir(srv->ctx, req->rcvid, req->data[0], &off, n);
  if(rc < 0)
    reply_status(srv, req->rcvid, rc);
  else
    reply_read(srv, req->rcvid, rc, off);
}

static void
dispatch_write(struct fs_server *srv, const struct ipc_request_msg *req)
{
  if(srv->ops->write == 0){
    reply_status(srv, req->rcvid, FS_ERR_NOSYS);
    return;
  }
  if(req->data[1] > 0xffffffffULL || req->data[2] > 0x7fffffffULL){
    reply_status(srv, req->rcvid, FS_ERR_INVAL);
    return;
  }
  uint off = (uint)req->data[1];
  uint n = (uint)req->data[2];
  if(n > 0 && ((req->grant_flags[0] & IPC_GRANT_R) == 0 || req->grant_len[0] < n)){
    reply_status(srv, req->rcvid, FS_ERR_INVAL);
    return;
  }

  int rc = srv->ops->write(srv->ctx, req->rcvid, req->data[0], off, n);
  reply_status(srv, req->rcvid, rc);
}

static void
fs_server_dispatch_one(struct fs_server *srv, const struct ipc_request_msg *req)
{
  if(req->tag == FS_OP_MOUNT){
    dispatch_mount(srv, req);
    return;
  }
  if(req->tag == FS_OP_FSCK){
    dispatch_fsck(srv, req);
    return;
  }
  if(req->tag < FS_OP_UNMOUNT || req->tag > FS_OP_FORGET){
    reply_status(srv, req->rcvid, EIPC_INVAL);
    return;
  }

  int src = check_session(srv, req);
  if(src < 0){
    reply_status(srv, req->rcvid, (req->tag == FS_OP_FORGET) ? FS_OK : src);
    return;
  }

  switch(req->tag){
  case FS_OP_UNMOUNT: {
    if(srv->ops->unmount == 0){
      reply_status(srv, req->rcvid, FS_ERR_NOSYS);
      break;
    }
    int rc = srv->ops->unmount(srv->ctx);
    if(rc != FS_ERR_BUSY && rc != FS_ERR_NOSYS)
      srv->mounted = 0;
    reply_status(srv, req->rcvid, rc);
    break;
  }
  case FS_OP_LOOKUP: {
    if(srv->ops->lookup == 0){
      reply_status(srv, req->rcvid, FS_ERR_NOSYS);
      break;
    }
    uint nlen = 0;
    int nrc = read_name_grant(srv, req, &nlen);
    if(nrc != FS_OK){
      reply_status(srv, req->rcvid, nrc);
      break;
    }
    struct fs_node_info ni;
    memset(&ni, 0, sizeof(ni));
    int rc = srv->ops->lookup(srv->ctx, req->data[0],
                              srv->name_buf, nlen, &ni);
    if(rc == FS_ERR_AGAIN){
      struct fs_waiter *w = fs_alloc_waiter(srv);
      if(w == 0){
        reply_status(srv, req->rcvid, FS_ERR_BUSY);
        break;
      }
      w->rcvid = req->rcvid;
      w->tag = FS_OP_LOOKUP;
      w->badge = req->badge;
      w->inum = req->data[0];
      w->name_len = nlen;
      memmove(w->name, srv->name_buf, nlen + 1);
      break;
    }
    if(rc == FS_OK)
      reply_node(srv, req->rcvid, &ni);
    else
      reply_status(srv, req->rcvid, rc);
    break;
  }
  case FS_OP_CREATE: {
    if(srv->ops->create == 0){
      reply_status(srv, req->rcvid, FS_ERR_NOSYS);
      break;
    }
    uint nlen = 0;
    int nrc = read_name_grant(srv, req, &nlen);
    if(nrc != FS_OK || is_dot_or_dotdot(srv->name_buf, nlen)){
      reply_status(srv, req->rcvid, FS_ERR_INVAL);
      break;
    }
    struct fs_node_info ni;
    memset(&ni, 0, sizeof(ni));
    int rc = srv->ops->create(srv->ctx, req->data[0],
                              srv->name_buf, nlen,
                              (short)req->data[1], (int)req->data[2], &ni);
    if(rc == FS_OK)
      reply_node(srv, req->rcvid, &ni);
    else
      reply_status(srv, req->rcvid, rc);
    break;
  }
  case FS_OP_MKNOD: {
    if(srv->ops->mknod == 0){
      reply_status(srv, req->rcvid, FS_ERR_NOSYS);
      break;
    }
    uint nlen = 0;
    int nrc = read_name_grant(srv, req, &nlen);
    if(nrc != FS_OK || is_dot_or_dotdot(srv->name_buf, nlen)){
      reply_status(srv, req->rcvid, FS_ERR_INVAL);
      break;
    }
    struct fs_node_info ni;
    memset(&ni, 0, sizeof(ni));
    int rc = srv->ops->mknod(srv->ctx, req->data[0],
                             srv->name_buf, nlen,
                             (short)req->data[1], (short)req->data[2], &ni);
    if(rc == FS_OK)
      reply_node(srv, req->rcvid, &ni);
    else
      reply_status(srv, req->rcvid, rc);
    break;
  }
  case FS_OP_UNLINK: {
    if(srv->ops->unlink == 0){
      reply_status(srv, req->rcvid, FS_ERR_NOSYS);
      break;
    }
    uint nlen = 0;
    int nrc = read_name_grant(srv, req, &nlen);
    if(nrc != FS_OK || is_dot_or_dotdot(srv->name_buf, nlen)){
      reply_status(srv, req->rcvid, FS_ERR_INVAL);
      break;
    }
    int rc = srv->ops->unlink(srv->ctx, req->data[0], srv->name_buf, nlen);
    reply_status(srv, req->rcvid, rc);
    break;
  }
  case FS_OP_LINK: {
    if(srv->ops->link == 0){
      reply_status(srv, req->rcvid, FS_ERR_NOSYS);
      break;
    }
    uint nlen = 0;
    int nrc = read_name_grant(srv, req, &nlen);
    if(nrc != FS_OK || is_dot_or_dotdot(srv->name_buf, nlen)){
      reply_status(srv, req->rcvid, FS_ERR_INVAL);
      break;
    }
    int rc = srv->ops->link(srv->ctx, req->data[0], req->data[1],
                            srv->name_buf, nlen);
    reply_status(srv, req->rcvid, rc);
    break;
  }
  case FS_OP_READ:
    dispatch_read(srv, req);
    break;
  case FS_OP_READDIR:
    dispatch_readdir(srv, req);
    break;
  case FS_OP_WRITE:
    dispatch_write(srv, req);
    break;
  case FS_OP_STAT: {
    if(srv->ops->stat == 0){
      reply_status(srv, req->rcvid, FS_ERR_NOSYS);
      break;
    }
    struct fs_stat_info st;
    memset(&st, 0, sizeof(st));
    int rc = srv->ops->stat(srv->ctx, req->data[0], &st);
    if(rc == FS_OK)
      reply_stat(srv, req->rcvid, &st);
    else
      reply_status(srv, req->rcvid, rc);
    break;
  }
  case FS_OP_TRUNC: {
    if(srv->ops->trunc == 0){
      reply_status(srv, req->rcvid, FS_ERR_NOSYS);
      break;
    }
    int rc = srv->ops->trunc(srv->ctx, req->data[0]);
    reply_status(srv, req->rcvid, rc);
    break;
  }
  case FS_OP_FORGET:
    if(srv->ops->forget != 0)
      srv->ops->forget(srv->ctx, req->data[0], req->data[1]);
    reply_status(srv, req->rcvid, FS_OK);
    break;
  default:
    reply_status(srv, req->rcvid, EIPC_INVAL);
    break;
  }
}

static void
fs_server_pump_waiters(struct fs_server *srv)
{
  if(srv->nwaiters == 0)
    return;

  for(int i = 0; i < FS_MAX_WAITERS; i++){
    struct fs_waiter *w = &srv->waiters[i];
    if(!w->active)
      continue;
    if(!srv->mounted || w->badge == 0 || w->badge != srv->client_badge){
      uint64 rcvid = w->rcvid;
      fs_free_waiter(srv, w);
      reply_status(srv, rcvid, FS_ERR_UNMOUNTED);
      continue;
    }
    if(w->tag == FS_OP_READ){
      int rc = srv->ops->read(srv->ctx, w->rcvid, w->inum, &w->off, &w->tot, w->n);
      if(rc == FS_ERR_AGAIN)
        continue;
      uint64 rcvid = w->rcvid;
      uint off = w->off;
      fs_free_waiter(srv, w);
      if(rc < 0)
        reply_status(srv, rcvid, rc);
      else
        reply_read(srv, rcvid, rc, off);
    } else if(w->tag == FS_OP_LOOKUP){
      struct fs_node_info ni;
      memset(&ni, 0, sizeof(ni));
      int rc = srv->ops->lookup(srv->ctx, w->inum, w->name, w->name_len, &ni);
      if(rc == FS_ERR_AGAIN)
        continue;
      uint64 rcvid = w->rcvid;
      fs_free_waiter(srv, w);
      if(rc == FS_OK)
        reply_node(srv, rcvid, &ni);
      else
        reply_status(srv, rcvid, rc);
    }
  }
}

static void
fs_server_pump_deferred(struct fs_server *srv)
{
  while(srv->def_cnt > 0){
    struct ipc_request_msg *head = &srv->deferred[srv->def_head];
    if(fs_server_has_inflight(srv) && !fs_op_is_readonly_concurrent(head->tag))
      break;
    struct ipc_request_msg dreq = *head;
    srv->def_head = (srv->def_head + 1) % FS_MAX_DEFERRED;
    srv->def_cnt--;
    fs_server_dispatch_one(srv, &dreq);
  }
}

void
fs_server_run(struct fs_server *srv)
{
  struct ipc_request_msg req;
  struct ipc_async_done done[16];
  while(ipc_loop_next(&srv->loop, &req) == EIPC_OK){
    if(req.tag == IPC_TAG_NOTIFY){
      if((req.notify & IPC_NOTIFY_ASYNC) && srv->bc != 0){
        int n;
        while((n = ipc_areap(srv->recv_cap, done, 16)) > 0){
          for(int i = 0; i < n; i++)
            (void)bcache_complete_async(srv->bc, &done[i]);
        }
        fs_server_pump_waiters(srv);
        bcache_clear_errors(srv->bc);
        fs_server_pump_deferred(srv);
      }
      continue;
    }
    if(req.rcvid == 0)
      continue;

    if(req.tag == FS_OP_PING){
      reply_status(srv, req.rcvid, FS_OK);
      continue;
    }

    if(srv->def_cnt > 0 ||
       (fs_server_has_inflight(srv) && !fs_op_is_readonly_concurrent(req.tag))){
      if(fs_enqueue_deferred(srv, &req) < 0)
        reply_status(srv, req.rcvid, FS_ERR_BUSY);
      continue;
    }

    fs_server_dispatch_one(srv, &req);
  }
}
