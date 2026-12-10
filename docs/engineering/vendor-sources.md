# 隨附的壓縮函式庫

Archiver 的 CMake 建置直接使用 `third_party/` 中的靜態壓縮函式庫。來源檔內容採用裁減基準 `2aac8cc428d18e46bb75aa993ccf352928685f55`，完整上游發行版可從各版本來源取得。 [最初的匯入提交](https://github.com/urfox101/archiver-cpp/commit/89239587859606df7487af28180649953d6f76e4)

| 函式庫 | 版本 | 保留範圍 |
| --- | --- | --- |
| zlib | [1.3.1](https://github.com/madler/zlib/tree/v1.3.1) | 根目錄的 26 個 C 來源與標頭、授權與 README 檔 |
| bzip2 | [1.0.8](https://sourceware.org/bzip2/) | 頂層 CMake 使用的 7 個 C 來源、2 個標頭、授權與 README 檔。根目錄的獨立程式來源（`bzip2.c` 等）已在前次裁減移除 |
| Zstandard | [1.5.6](https://github.com/facebook/zstd/tree/v1.5.6) | `lib/` 與 `build/cmake/` 全部、MSVC 分支讀取的 `build/VS2010/libzstd-dll/libzstd-dll.rc`、README 引用的 7 張圖片、授權與 README 檔 |

Zstandard 的 `lib/` 保留所有舊版解碼、字典建構及選用模組。Windows 安裝程式與 Debian 套件都會納入三個函式庫的 `LICENSE`。

裁減移除了 Archiver 建置未引用的上游開發工具、範例、測試資料與備用建置檔。上游 README 的建置指示適用於完整上游發行版。從專案根目錄執行建置和測試。Linux 與 Windows 的打包參數列於工作流程。 [快速建置](../../README.md#快速建置) · [GitHub Actions 工作流程](../../.github/workflows)

## 裁減規模

以 `2aac8cc` 的 Git 追蹤路徑為分母。以下數字以本次隨附來源裁減為範圍。

| 指標 | 基準 | 移除 | 比例 |
| --- | ---: | ---: | ---: |
| 所有追蹤檔案 | 1,137 | 770 | 67.72% |
| `third_party/` 檔案位元組（Git 物件大小） | 13,665,938 | 8,629,504 | 63.15% |
| 原始碼、建置檔和指令碼 | 602 | 416 | 69.10% |
| C、C++、組合語言等原生來源實體行數 | 207,508 | 82,748 | 39.88% |

原始碼檔案依副檔名計數（C、C++、組合語言、Python、shell、PowerShell、批次檔、CMake、`.yml`、`.rc`、`.def`），建置檔另外包含 `CMakeLists.txt`、`Makefile` 和 `configure`。原生來源行數包含註解和空行。`third_party/` 基準為 950 個檔案、13,665,938 位元組，裁減後保留 180 個檔案、5,036,434 位元組。
