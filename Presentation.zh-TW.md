# 專題報告講稿大綱：僅使用自訂 TCP

本大綱依 Ubuntu 24.04 評分路徑編排。繳交版原始碼與 Makefile 不含 HTTP／WebSocket 伺服器、瀏覽器 API 或前端建置目標；用戶端請求皆使用自訂二進位 TCP 協定。

## 報告前準備

```bash
make clean && make
make stress
```

`make stress` 會以隔離的 SQLite 資料庫執行 128 執行緒、10 輪搶位、CRC 錯誤封包檢查、IPC 計數查詢與安全關閉。請截取實際輸出，不要以估算數值代替。

## 組員 A — Prefork 伺服器與 IPC

**程式碼：** `core/server.c` · **概念：** `fork`、共用監聽 socket、`shm_open`、`mmap`、行程共享 robust mutex、`sigwait`、`waitpid`

說明 master 如何先建立 TCP listener 和共享計數區，再 fork workers。Workers 接收連線，並在行程共享 mutex 保護下更新計數。收到 SIGINT/SIGTERM 後，master 通知並回收所有 worker、輸出計數，再解除連結共享記憶體。

## 組員 B — 二進位協定與共用函式庫

**程式碼：** `core/protocol.h`、`core/protocol.c`

展示 12-byte header，介紹 `AUTH_REQ`、`HOLD_REQ`、`CONFIRM_REQ`、`CANCEL_REQ`、`STATS_REQ`、`ERROR_RESP`。說明 network byte order、64 KiB payload 上限、CRC32 計算範圍、保留 flags 與 socket timeout。`seat-server` 和 `stress-client` 都連結 `libspaceflow.so`。

## 組員 C — 併發用戶端與實測

**程式碼：** `core/demo.c`、`tests/stress.sh`

展示 128 個執行緒經 barrier 同步啟動、10 輪競爭 A2、每輪僅一位勝出者，以及實際執行輸出的 latency 和 throughput。每輪結束會取消勝出者的保留，再進入下一輪。Ubuntu 壓力測試完成前不要報告數值。

## 組員 D — 原子化訂位與資料庫初始化

**程式碼：** `core/booking.c`、`core/booking.h`、`core/seed.c`

說明 `BEGIN IMMEDIATE`、精確檢查 `sqlite3_changes()`，以及未完整保留所有座位時的 rollback。`seed-db` 會建立 SQLite schema 和含 96 個座位的範例場次，不會啟動網路服務。保留預設 90 秒後逾期。

## 執行證據截圖

請從實際 `make stress` 終端擷取：

1. 128 執行緒、10 輪勝出檢查、吞吐量與延遲百分位。
2. IPC 計數器回覆。
3. 關閉摘要，顯示 `active_workers=0`、worker 回收及 shared-memory 清理。
