# SpaceFlow C：高併發 Client-Server 網路服務

SpaceFlow 是以 C 語言實作、目標環境為 Ubuntu 24.04 的演唱會訂位服務。期末專題的核心路徑是多執行緒 `stress-client`，透過自訂二進位 TCP 協定連到 Prefork 多行程 `seat-server`。SQLite 仍負責原子化保留、確認、取消座位，以及預設 90 秒的保留期限。

為符合老師規定，已移除瀏覽器服務及其 HTTP/JSON API。繳交版本的建置目標不含 HTTP 或 WebSocket 伺服器、路由與前端；所有用戶端請求都走自訂二進位 TCP 協定。

## 建置與啟動

在 Ubuntu 安裝相依套件：

```bash
sudo apt update
sudo apt install build-essential libsqlite3-dev
```

建置程式與共用函式庫：

```bash
make clean
make
```

初始化範例座位資料，並執行 128 執行緒、10 輪壓力測試、CRC 檢查、IPC 計數與安全關閉驗證：

```bash
make test
```

只跑壓力測試，也可以調整規模：

```bash
make stress
make stress STRESS_CLIENTS=256 STRESS_ROUNDS=10
```

只初始化資料庫，不啟動任何網路服務：

```bash
make init
```

伺服器預設啟動 8 個工作行程，可用 `SPACEFLOW_WORKERS` 設定 1–64 個。一般訂位資料存於 `data/bookings.sqlite3`；用 `SPACEFLOW_DATA` 可指定其他目錄。`make init` 會建立 SQLite schema 和含 96 個座位的範例場次，不會監聽任何網路埠。

服務模擬座位保留、確認與取消，不處理付款或出票。

`make stress` 會建立臨時資料庫，在 loopback 隨機埠啟動二進位伺服器，讓 128 個用戶端執行緒同時競爭 A2 共 10 輪，接著驗證損毀 CRC 封包、查詢 IPC 計數器、傳送 SIGTERM，並確認工作行程全部退出及共享記憶體已解除連結。

## 系統架構

```text
stress-client（128 pthreads）--自訂二進位 TCP--> seat-server master
                                               | fork
                                               +--> worker 1 --+
                                               +--> worker 2 --+--> SQLite
                                               +--> worker N --+
                                               | POSIX shared memory
                                               + process-shared robust mutex
```

Master 建立 loopback 監聽 socket、POSIX 共享記憶體統計區與行程共享 mutex，再 fork 指定數量的工作行程。工作行程繼承監聽 socket，分別接受連線，各自使用 SQLite 連線。訂位使用 `BEGIN IMMEDIATE`、精確檢查 `sqlite3_changes()`，並在座位數不符時回滾，避免超賣或只保留到部分連座。確認與取消會以單一 SQL 更新整組憑證座位。

`libspaceflow.so` 封裝 TCP 完整收送、socket timeout、封包編解碼、CRC32、位元組序 helper，以及可供多執行緒／多行程使用的 logging。`seat-server` 和 `stress-client` 都連結這個函式庫並使用 `$ORIGIN` 執行期路徑。SQLite 訂位交易保留在 `libbooking.so`。

IPC 計數器由行程共享 mutex 保護：`total_requests` 計算收到的協定封包（包括驗證與 stats 封包）；`held_count`、`confirmed_count` 計算成功操作；`rejected_count` 計算失敗或無效請求；`checksum_errors` 計算 CRC 錯誤；`active_workers` 是目前工作行程數。

## 自訂二進位應用層協定

所有多位元組整數採 network byte order。Header 固定 12 bytes，`length` 表示 payload 長度，`flags` 保留且必須為 0。CRC32 使用標準反射多項式 `0xEDB88320`、初始與結尾 XOR `0xffffffff`，計算範圍為 header 前 8 bytes（`length`、`opcode`、`flags`）加上 payload；checksum 欄位本身不納入。兩端都會驗證 CRC；payload 上限為 64 KiB。

| 欄位 | 大小 | 說明 |
| --- | ---: | --- |
| Length | 4 bytes | Payload 長度，uint32 |
| Opcode | 2 bytes | Request 或 response 類型 |
| Flags | 2 bytes | 保留欄位，傳送 0 |
| Checksum | 4 bytes | 覆蓋指定 header 與 payload 的 CRC32 |
| Payload | 可變 | 各 opcode 的資料 |

| Request opcode | Response opcode | Payload |
| --- | --- | --- |
| `AUTH_REQ 0x0001` | `AUTH_RESP 0x8001` | 32-byte 服務 token；response 含 16-bit status |
| `HOLD_REQ 0x0010` | `HOLD_RESP 0x8010` | `session:u32, user:u32, count:u16, budget:u32, key_length:u16, seat bytes` |
| `CONFIRM_REQ 0x0011` | `CONFIRM_RESP 0x8011` | `session:u32, user:u32, key_length:u16, 32-byte hold token` |
| `CANCEL_REQ 0x0012` | `CANCEL_RESP 0x8012` | `session:u32, user:u32, key_length:u16, 32-byte hold token` |
| `STATS_REQ 0x0020` | `STATS_RESP 0x8020` | Request 為空；response 為 `status:u16, total_requests:u64, held_count:u64, confirmed_count:u64, rejected_count:u64, checksum_errors:u64, active_workers:u64` |
| — | `ERROR_RESP 0x80ff` | Status、訊息長度、UTF-8 錯誤訊息 |

訂位 response 為 `status:u16, value_length:u16, value bytes`；value 可為保留憑證或建議座位。`ERROR_RESP` 為 `status:u16, message_length:u16, UTF-8 message`。Status code：`0 OK`、`1 ALTERNATIVE`、`2 STALE`、`3 CLOSED`、`4 LIMIT`、`5 NONE`、`6 INVALID`、`7 AUTH`、`8 CHECKSUM`、`9 TIMEOUT`、`10 INTERNAL`、`11 BUSY`。

## 安全與可靠性

- **驗證：** 每條 TCP 連線先傳 `AUTH_REQ`；伺服器以 constant-time 比較 32-byte token。伺服器管理者透過 `SPACEFLOW_CORE_KEY` 提供 32-byte token。壓力測試使用固定 token，但只用於隔離的 loopback 測試。
- **完整性：** CRC32 可偵測封包意外損毀。檢查失敗時伺服器回覆 `ERROR_RESP` 與 `CHECKSUM`，並增加 IPC 計數器。CRC32 不是加密，也不能防止惡意連線者竄改資料。
- **Timeout：** 接受端與用戶端 socket 都設定 `SO_RCVTIMEO`、`SO_SNDTIMEO`；連線建立也有 poll timeout。
- **Graceful shutdown：** Master 使用 `sigwait` 接收 SIGINT/SIGTERM，通知工作行程停止，以 `waitpid` 回收各 PID，輸出 IPC 摘要，摧毀 mutex、解除 mmap 並 unlink POSIX shared-memory 物件。
- **原子化訂位：** SQLite 序列化同時寫入的請求。兩席連座要麼全數保留，要麼全數回滾；預設 90 秒後逾期。

## 壓力測試輸出與截圖

`make stress` 預設用 `pthread_barrier_wait` 同步 128 個執行緒，每輪同時送出 HOLD。程式輸出每輪結果、成功數、替代／拒絕數、錯誤／timeout、每秒請求數，以及 latency 的 min/avg/P50/P95/P99/max。每輪 A2 必須恰有一位勝出者；結束後會取消該保留再進入下一輪。

期末報告建議截取以下終端畫面：

1. 128 執行緒、10 輪測試摘要，包含每輪勝出數、吞吐量與延遲百分位。
2. `IPC counters` 行，顯示 `total_requests`、`held_count`、`confirmed_count`、`rejected_count`、`checksum_errors`、`active_workers`。
3. 關閉日誌，顯示 `active_workers=0`、工作行程退出／回收，以及 shared-memory unlink。

`make test` 只執行壓力測試腳本。繳交版不含 HTTP/WebSocket 服務，因此不會啟動或測試此類服務。

## 組員分工

以下是分工範本，提交前請填入實際組員姓名並核對每人的實際貢獻；這份範本不代表已完成的歷史分工。

| 組員 | 檔案／模組 | 負責項目 |
| --- | --- | --- |
| A — `[姓名]` | `core/server.c`、IPC | Prefork master/worker、共享計數器、Graceful shutdown |
| B — `[姓名]` | `core/protocol.c`、`core/protocol.h` | 二進位封包、CRC32、socket wrapper、驗證 handshake |
| C — `[姓名]` | `core/demo.c`、`tests/stress.sh` | Barrier 壓力用戶端、吞吐／延遲報表、競爭測試 |
| D — `[姓名]` | `core/booking.c`、`core/booking.h`、`core/seed.c` | SQLite 原子訂位規則、90 秒保留、範例座位資料初始化 |

## GitHub 提交

這份專案是 ZIP 壓縮檔，目前沒有 Git 歷史紀錄或組員的 GitHub remote。繳交前請將最終原始碼放到組員的 GitHub repository 並推送。請先確認目標 repository；不要推送到原始 README 連結的上游專案。

## 建置產物

`make` 建置 `seed-db`、`seat-server`、`stress-client`、`libspaceflow.so`、`libbooking.so`。`make clean` 會移除執行檔與函式庫，保留資料庫。HTTP/JSON 瀏覽器服務及前端原始碼已自繳交版本排除。
