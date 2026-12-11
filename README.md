# Archiver

**Archiver** 是將 [stevenke1981/Archiver](https://github.com/stevenke1981/Archiver) 以現代 **C++20** 完全重寫並補完優化的跨平台壓縮檔管理工具與命令列套件，支援 **Linux x86_64** 與 **Windows x86_64**。Windows 版將壓縮函式庫與 MinGW 執行期靜態連結，使用 Windows 系統 UCRT。

## 安裝 v1.4.0

從 [GitHub Release](https://github.com/urfox101/archiver-cpp/releases/tag/v1.4.0) 下載適用的安裝檔與 `SHA256SUMS.txt`。

- **Windows x64** — 執行 `archiver-cpp-1.4.0-windows-x64-setup.exe`。安裝程式會先解除安裝已登錄的舊版 Archiver，再將 `archiver.exe`、`rarc.exe` 與預設 SVG 圖示主題（`themes\default`）安裝至目前帳戶的 `%LOCALAPPDATA%\Programs\archiver`。移除先前安裝於所有使用者的版本時，Windows 可能要求管理員同意。可從開始功能表開啟 **Archiver**，或透過「已安裝的應用程式」解除安裝。
- **Ubuntu 22.04 amd64** — 在下載目錄執行 `sudo apt install ./archiver-cpp_1.4.0_amd64.deb`。安裝後，執行 `rarc --version` 確認版本，或用 `rarc --help` 查看指令。解除安裝可執行 `sudo apt remove archiver-cpp`。

### 在 Windows 檔案總管使用

在一個檔案、資料夾或壓縮檔上按右鍵，開啟 **Archiver** 子選單。Windows 11 可在「顯示其他選項」找到它。每次對一個項目操作。

- **加入壓縮檔…** — 開啟 Archiver 的加入壓縮檔對話框。**加入「名稱.zip」** 直接在旁邊建立 ZIP，檔名是完整的原名稱加上 `.zip`，例如 `sample.txt` 會成為 `sample.txt.zip`。同名檔案已存在時，新檔會加上編號，例如 `sample.txt (2).zip`。
- **解壓縮** — 支援的壓縮檔另有 **解壓縮檔案…**（選擇目的地）、**解壓縮到此處** 與 **解壓縮到「壓縮檔名稱\」**（放入旁邊的同名資料夾）。
- **測試壓縮檔** — 檢查壓縮檔內容是否完整。
- **CRC / SHA** — 計算所選項目的 CRC-32 或 SHA-256。
- **開啟壓縮檔** — 選擇子選單的 **開啟壓縮檔**，或「開啟檔案的應用程式」中的 **Archiver**。要讓雙擊一律使用 Archiver，可在 Windows「設定 → 應用程式 → 預設應用程式」依副檔名指定。已選定的預設程式會保留。

## 相較原版 Rust 專案的補完與優化

- **Windows 原生三窗格與圖示主題**。支援大／小圖示工具列、導覽與即時篩選、資料夾樹、七欄檔案清單、預覽與註解、可取消的背景操作。預設主題有 23 枚由內建 GPT Image 生成的原創圖示，應用程式與安裝程式使用同一個多尺寸 ICO。可以探索、切換和匯出 `themes/` 主題包。
- **Windows 原生介面與靜態壓縮函式庫**：靜態連結 `zlib`、`bzip2`、`zstd` 與原生 Win32 GUI，不再受限於 wgpu/Windows 10+ 門檻。
- **零相依 FIPS-197 / RFC 加密模組**：內建純 C++20 `CRC32`、`SHA-1`、`HMAC-SHA1`、`PBKDF2-HMAC-SHA1`、**WinZip AE-2 AES-256-CTR** 與常數時間 MAC 比對，密碼金鑰與狀態於解構時自動安全覆寫清零（`secure_zero`）。
- **多執行緒加速**：內建 RFC 1952 多區塊平行 Gzip 壓縮（`ParGz`）與多執行緒 Zstd 壓縮，支援 `ARCHIVER_THREADS` 環境變數控制執行緒上限（1..64）。
- **嚴格安全防護**：全格式統一採用 `safe_join()` 阻擋 Zip-Slip（`../`、絕對路徑、Windows 反斜線與磁碟機前綴）、原子暫存寫入（RAII `ScopeGuard` 自動清理）、CSV 試算表公式注入防禦、HTML XSS 跳脫。
- **補完 `rarc` CLI 指令**：在 100% 相容原版 `l / t / x / c / a / comment / ce / xe / rn / cv`、`--json` 與結束代碼（`0/1/2/3/4`）之外，新增 **`d`（刪除項目）**、**`report`（TXT/CSV/HTML 報告）**、**`preview`（文字/圖片/十六進位預覽）** 與 **`info`（壓縮率與統計摘要）**。

## 支援格式（原生靜態內建）

| 格式 | 建立 | 列出／解壓／測試 | 加入／刪除／重新命名 | 加密 | 壓縮等級 |
|---|:---:|:---:|:---:|:---:|:---:|
| ZIP (`.zip`, `.jar`) | ✅ | ✅ | ✅（原地重組） | ✅ WinZip AES-256 (AE-2) | 0–9 |
| TAR (`.tar`, USTAR + PAX) | ✅ | ✅ | ✅ | — | 無 |
| TAR.GZ (`.tar.gz`, `.tgz`) | ✅（多執行緒） | ✅ | ✅ | — | 0–9 |
| TAR.BZ2 (`.tar.bz2`, `.tbz2`, `.tbz`) | ✅ | ✅ | ✅ | — | 1–9 |
| TAR.ZST (`.tar.zst`, `.tzst`) | ✅（多執行緒） | ✅ | ✅ | — | 1–22 |
| GZ / BZ2 / ZST（單一檔案） | ✅ | ✅ | ✗ | — | 依格式 |

## Windows 圖示主題

Windows 主題延用 `pack.json` 的 `icons` SVG 對照表。可在 `pngs` 以相同鍵名指定個別 PNG，供 Windows 優先繪製。PNG 須為正方形、邊長最多 512 像素且檔案小於 1 MiB。SVG 仍可用於純 SVG 主題，或在 PNG 無法解碼時繪製該圖示。

若某個圖示有針對小尺寸調整的版本，可在 `png_variants` 下使用 `"16"`、`"20"` 或 `"24"` 對應圖示鍵名與 PNG 路徑。例如 `"png_variants": {"16": {"add": "add.16.png"}}`。尺寸相符時會優先使用該版本，其餘尺寸使用一般 PNG 或 SVG。

## 快速建置

### Linux x86_64 (Release + CTest)

```bash
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DARCHIVER_BUILD_TESTS=ON
cmake --build build
ctest --test-dir build --output-on-failure
```

### Windows x86_64 靜態交叉編譯 (MinGW-w64)

```bash
cmake -S . -B build-win64 -G Ninja \
  -DCMAKE_SYSTEM_NAME=Windows \
  -DCMAKE_C_COMPILER=x86_64-w64-mingw32-gcc-posix \
  -DCMAKE_CXX_COMPILER=x86_64-w64-mingw32-g++-posix \
  -DCMAKE_BUILD_TYPE=Release \
  -DARCHIVER_BUILD_TESTS=OFF \
  -DCMAKE_EXE_LINKER_FLAGS="-static -static-libgcc -static-libstdc++"
cmake --build build-win64
```

## 授權

MIT License。
