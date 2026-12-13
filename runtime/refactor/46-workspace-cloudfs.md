# 云端流量沙箱、事务化 R2 Workspace 与跨端 Memory Fork 设计

目标：在 `wisp.me`（Cloudflare Workers + R2 + D1）与 VMIA 五端宿主（Browser / macOS / Linux / Windows / ESP32）上，提供**算力在端侧、流量受控审计、存储事务化崩溃一致、支持 O(1) Fork 与活内存迁移**的云端工作区系统，同时比 `JuiceFS + SQLite + Litestream` 轻一个数量级（零外部守护进程、零 FUSE 热迁移冲突）。

---

## 1. 核心领域模型：Workspace 与 Sandbox 解耦

| 概念 | 职责与所有权 | 生命周期 | 关键操作 |
| --- | --- | --- | --- |
| **Workspace（工作区）** | **数据所有权、版本历史与分叉单位**（类 Git Repo / CoW Volume）：持有不可变文件树 Manifest（`/` 上层 Overlay + `/drive`）与可选的活进程内存态（`memory_blob`）。 | 持久化（云端 R2 + D1 为唯一真值） | `create`、`commit`、`fork`（O(1)）、`rollback`（10ms）、`diff`、`share` |
| **Sandbox（沙箱实例）** | **临时算力与隔离边界**：挂载 `只读基础镜像 + 1 个 Workspace`，承载多进程 Linux / Wine / GPU 执行与受控网络出口。 | 临时（随时启动、暂停、跨端迁移、销毁） | `start`、`pause/snapshot`、`migrate`、`exec`、`egress policy` |

> **关键不变量（一致性铁律）**：活进程内存快照（`memory_blob`）必须**强绑定到拍快照那一刻的精确不可变 `workspace_rev`**。Memory Fork 只能以该精确 `(workspace_id, rev)` 为父节点派生新 Workspace，绝不允许把活内存嫁接到文件树已分叉的任意旧 Workspace（防止 `fd` 偏移、页缓存、SQLite WAL 撕裂）。

---

## 2. 存储布局与崩溃一致事务（R2 CAS + D1 原子指针）

### 2.1 内容寻址不可变块（R2）
- R2 只存**不可变对象**：`blobs/<tenant_key>`，其中 `tenant_key = HMAC-SHA256(tenant_salt, content_sha256)`。
  - **为什么加租户盐**：既保留同一用户/团队跨 Workspace、跨 Clone 的自动去重与 `Cache-Control: public, max-age=31536000, immutable` 永久缓存，又杜绝跨用户“秒传侧信道探测”（Deduplication Oracle）。
- **分块策略**：
  - 文件 ≤ 1 MiB：整文件一个 blob；
  - 文件 > 1 MiB：按 **固定 1 MiB 分块**（与现有 `imagefs.c` 1 MiB 块缓存对齐），修改大文件 1 字节只重传脏掉的那 1 MiB；
  - `/` 上层 Overlay 零碎小文件：忽略 `/tmp`、`/var/cache`、`/run`、`/proc`、`/sys`，异步聚合打包为增量 `overlay-<sha256>.tar.zst`（避免 `apk add` 触发数千次 R2 Class A 写请求）。

### 2.2 元数据表（Cloudflare D1）
```sql
CREATE TABLE workspaces (
  id             TEXT PRIMARY KEY,
  owner_id       TEXT NOT NULL,
  parent_id      TEXT,
  parent_rev     INTEGER,
  head_rev       INTEGER NOT NULL DEFAULT 0,
  head_manifest  TEXT NOT NULL,          -- R2 blob key of current Manifest JSON
  memory_blob    TEXT,                   -- 可选：绑定到 head_rev 的活内存快照 blob key
  lease_token    TEXT,                   -- 单写者租约，防多端脑裂
  lease_exp      INTEGER NOT NULL DEFAULT 0,
  updated_at     INTEGER NOT NULL
);

CREATE TABLE workspace_revs (
  workspace_id   TEXT NOT NULL,
  rev            INTEGER NOT NULL,
  manifest_key   TEXT NOT NULL,
  memory_blob    TEXT,
  created_at     INTEGER NOT NULL,
  PRIMARY KEY (workspace_id, rev)
);

CREATE TABLE blob_refs (
  blob_key       TEXT PRIMARY KEY,
  size_bytes     INTEGER NOT NULL,
  ref_count      INTEGER NOT NULL DEFAULT 0,
  created_at     INTEGER NOT NULL
);
```

### 2.3 两阶段崩溃一致提交（Shadow Paging + Atomic Flip）
保证：**即使断网、关标签页或崩溃，R2 上永远是几秒前完整合法的事务点，绝不出现半拉子损坏状态。**

1. **阶段 1 — 本地 O(1) COW 切点（< 2ms）**：
   - 每隔 N 秒（默认 5–10 秒）或空闲/`visibilitychange`/`fsync` 时，`cloudfs` 持短锁对脏块做 **COW 引用计数分离**（后续 guest 写走新页，上传线程只读不可变切点，消除 `vmia-mt.wasm` 多核竞态与 UAF）。
2. **阶段 2 — 异步上传不可变块到 R2（远端无感）**：
   - 将切点内所有未上传的新块 `PUT /api/blobs/<key>` 到 R2，并上传新 `manifest-<key>.json`。
   - 传输中断时远端 `head_rev` 纹丝不动，孤儿块留给后台 GC。
3. **阶段 3 — 单条 D1 原子指针翻转**：
   ```sql
   UPDATE workspaces
      SET head_rev = head_rev + 1,
          head_manifest = ?,
          memory_blob = ?,
          updated_at = ?
    WHERE id = ? AND head_rev = ? AND lease_token = ?;
   ```
   - 同时写入 `workspace_revs`（保留最近 N 个历史点，支持 10ms `rollback`）并校验/递增新块在 `blob_refs` 的引用计数。
   - **冲突处理（`409 Conflict`）**：若离线期间另一设备已推进 `head_rev`，客户端**自动将本地未提交脏块提交为派生冲突分支**（`auto-fork-conflict-<ts>`），绝不覆盖远端，也绝不丢失离线改动。

### 2.4 后台 GC（防 ABA 悬空指针）
- 定时任务仅删除满足 `ref_count = 0 AND created_at < now - 24h` 的孤儿块（24 小时宽限期彻底消除“刚上传完未提交 Manifest 就被误删”的竞态）。

---

## 3. 五端统一内核抽象（`core/fs/cloudfs.h`）

遵循 `core/` 分层红线：**全部文件树、COW 切点、脏块追踪、Write-Back 状态机与两阶段提交逻辑在 `core/fs/cloudfs.{h,c}` 中实现一次**，实现标准 `KernelFsOps`；各宿主只提供 2 个极简回调表：

```c
typedef struct {
    void *ctx;
    int (*get)(void *ctx, const char *key, void *out, size_t cap, size_t *out_len);
    int (*put)(void *ctx, const char *key, const void *data, size_t len, int pinned_dirty);
    void (*unpin)(void *ctx, const char *key);
} HostLocalCache;

typedef struct {
    void *ctx;
    int (*manifest_get)(void *ctx, const char *ws_id, uint64_t *rev, char *json, size_t cap, size_t *len);
    int (*manifest_commit)(void *ctx, const char *ws_id, uint64_t base_rev, const char *lease,
                           const char *manifest_key, const char *memory_blob, uint64_t *new_rev);
    int (*blob_get)(void *ctx, const char *key, void *out, size_t cap, size_t *len);
    int (*blob_put)(void *ctx, const char *key, const void *data, size_t len);
} HostWorkspaceTransport;
```

### 各平台适配矩阵

| 宿主平台 | `HostLocalCache`（本地可写缓存 + LRU，脏块禁止淘汰） | `HostWorkspaceTransport`（远端 R2/D1 通道） | 缺块阻塞模型 |
| --- | --- | --- | --- |
| **Browser (Chrome / Safari / Firefox)** | **Tier 1: OPFS** (`FileSystemSyncAccessHandle`)，上限 512 MiB LRU | `fetch()`（带会话 Cookie/JWT） | **`KERNEL_PARK`** 异步挂起 guest 线程，拉回后唤醒（不卡 Worker） |
| **微信内置浏览器 / 旧 WebView** | **Tier 2: IndexedDB**（256 KiB–1 MiB 大块批量事务）→ **Tier 3: 内存 `Map`** 兜底（不强依赖 OPFS 与 SAB） | 同上 | 同上（无 SAB 也能 100% 跑通） |
| **macOS / Linux / Windows** | `$VMIA_HOME/cache/blobs/`（复用已有 `HostFile`/`DirFs`） | 复用 `core/fetch/`（HTTP/1.1 + Mbed TLS） | 线程同步或异步等待 |
| **ESP32** | PSRAM 环形缓存 / SD 卡 / LittleFS（小块 16–64 KiB） | `esp_http_client` / `core/fetch/` | 同步小块拉取 |

> **与 FUSE（`core/fs/fuse/`）的分工**：内置 `cloudfs` 是默认云网盘方案（零外部 daemon 进程、五端通吃、100% 兼容快照热迁移）；FUSE 保留给桌面端挂载第三方驱动（如 `sshfs`、`rclone`），维持“有 FUSE 挂载时拒绝快照”的既有约束。

---

## 4. Memory Fork onto Workspace（活进程直接分叉到工作区）

1. **私有跨端 Fork（本人设备间）**：
   - 源端在安全点触发一次 `cloudfs` 切点（`rev = k`）+ `vmia.snapshot()`（GPU 自动通过 `KERNEL_SNAPSHOT_FILE_GPU` 热拔出）；
   - 优先使用 **增量脏页快照（相对上次基准快照只传改过的 64 KiB 脏页 + zstd 压缩）**，化解国内家宽上行带宽瓶颈（3–6 MB/s）；
   - 上传完成后在目标 Workspace 写入 `(head_rev = k, memory_blob = <key>)`，目标端通过 **R2 206 Range 懒加载**或 **WebRTC DataChannel Post-Copy (`VMIAPC01`)** 毫秒级唤醒继续执行。
2. **公开分享 / 协作 Fork（安全边界）**：
   - 默认仅 Fork **文件系统 Manifest**（冷启动干净环境），防止内存中的 TLS 密钥、API Token、Cookie 泄露；
   - 仅当用户显式确认“包含活内存（已脱敏）”时才允许对外共享 `memory_blob`。

---

## 5. 云端流量沙盒与身份防刷（`wisp.me` Worker）

- **流量沙盒（复用 `runtime/embed/wisp/cloudflare/`）**：
  - 强制屏蔽私有/内网 IP（`admit.mjs`）；
  - **游客默认严格域名白名单**（Alpine / GitHub / PyPI / npm 等安全源）+ 限速限并发 + 页面侧边栏实时流量审计日志（防被黑产当免费代理导致 Cloudflare 封号）；
  - 自定义外联域名仅向登录且通过风控/配额校验的用户开放（仍受 Cloudflare Workers `connect()` 仅支持 TCP + 禁 25 端口限制）。
- **轻量身份与防刷**：
  - **游客零门槛**：Cloudflare Turnstile（无感人机验证）+ 临时 Workspace（50 MB / 24h TTL 自动回收）；
  - **登录用户**：Better Auth + Cloudflare D1（支持 `anonymous()` 游客一键转正保留工作区，OAuth + 可选 Resend/阿里云邮件验证码）。

---

## 5.1 受控交接的存储切点

以 [cloudfs.h](../core/fs/cloudfs.h) 为核心接口。清单使用 VMIAWS02，记录分块大小、按长度编码的路径、文件大小及逐块长度和内容键，保留空洞、空格和换行。旧的文本清单不再读取。存储层的受控交接遵循以下顺序。

1. 控制端暂停全部 Guest 写入者，`freeze` 拒绝仍有写入或未释放提交任务的工作区。冻结后截取内存。普通写入、删除、重新加载和后台提交都受同一状态约束。
2. `prepare` 只上传不可变块、清单和内存，输出工作区、基准版本、唯一目标尝试号和两个内容键。此时不修改远程头指针。未发出提案前的失败可本地解冻。提案一旦产生，只能经持久裁决解冻。
3. 目标无租约启动。`stage` 校验给定内存和指定清单的加盐摘要，按内容键装载，并校验延迟读取的块。不得用最新版本替换。目标准备成功且仍暂停时源端才能请求转交。
4. `kernel_cloudfs_decide` 定义单次事务里的状态变化。后端须认证源和唯一目标、确认对象持久存在、锁定工作区及该次交接记录，并在同一事务中写入版本、清单、内存、全新租约和决定。只有持久提交后才能返回。取消同样须持久记录。所有写入入口均须校验当前租约。不得向失效或重复运行的客户端颁发写权限。
5. 应答丢失或网络故障时，两侧保持原状态并通过 `resolve(CLOUD_QUERY)` 重新确认。成功返回的一侧才可运行。接管后崩溃只可从目标侧经认证恢复，旧源不得自行解冻。协调端缺失时拒绝发起交接。带内存的提交和受管工作区提交均禁止冲突分支。

[单元测试](../../tests/core/test_cloudfs.c) 模拟事务、失联、进程重建及迟到请求。真实后端持久化、唯一目标认证、跨宿主暂停和恢复控制流尚未接入。下述 Web 模拟器不具备此能力。

## 6. 分阶段实施路线与当前状态

- **Phase 1（已完成并验证）**：
  - `core/fs/cloudfs.{h,c}` + ASan 单元测试 `tests/core/test_cloudfs.c`：已落地租户加盐 SHA-256 不可变块、O(1) COW 切点、两阶段原子提交、`409 Conflict` 自动分支、**`blobs_have` 批量去重**、**rsync 式可断点续传 `cut_commit` + `push_step`**，以及 **`CLOUDFS_SYNC_EXPLICIT`（端侧弱网）与 `CLOUDFS_SYNC_WRITEBACK`（云端内网双水位反压）** 双模式。
  - `/dev/vmia`（`core/fs/vmia_ctl.{h,c}`）与 1.8 KiB 零 libc 双架构静态命令 `/usr/bin/vmia`（`guest/ctl/vmia.c`）+ ASan 单测 `tests/core/test_vmia_dev.c` + `vmia.wasm` 端到端实跑通过。
  - `runtime/embed/web/serve.mjs` 本地模拟 `/api/blobs/have`、`/api/blobs/:key`、`/api/ws/:id/(manifest|fork|rollback)` 网关 + 浏览器端三级缓存 `workspace_store.mjs`（**OPFS → IndexedDB → Memory** + `pushCommit` 并发去重上传）端到端通过。
- **Phase 2（待落地，`wisp.me` 生产上线）**：
  - 将 `/wisp`（白名单+流量审计）、`/api/ws/*`（D1 事务）、`/api/blobs/*`（R2 CAS）合入 `wisp.me` Cloudflare Worker；
  - 接入 Turnstile + Better Auth (`anonymous()` 转正)。
- **Phase 3（待落地，原生端与增量内存 Fork）**：
  - 接入 macOS / Linux / Windows 原生 `core/fetch/` + `$VMIA_HOME/cache/blobs/` 适配器（`--workspace` CLI 参数）；
  - 为 `vmia.snapshot()` 补齐相对父快照的 64 KiB 脏页增量上传，与 Workspace 版本强绑定。
