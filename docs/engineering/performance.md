# Archiver 效能驗證

比較 `2aac8cc428d18e46bb75aa993ccf352928685f55` 與此次工作樹。兩版均使用 Windows 11 x64（22631）、Ryzen 9 3900X、MinGW GCC 16.2.0、CMake/Ninja Release 與靜態連結。每組各預熱兩次，再交錯執行兩版各七次。表內為耗時中位數，倍數是基準耗時除以候選耗時。

| 工作負載 | 基準 | 候選 | 速度倍數 |
| --- | ---: | ---: | ---: |
| 1,000 個同層資料夾 | 2.208 ms | 0.693 ms | 3.19× |
| 10,000 個同層資料夾 | 171.075 ms | 7.518 ms | 22.76× |
| 60,000 個同層資料夾 | 5,384.558 ms | 51.513 ms | **104.53×** |
| 10,000 個項目共用 128 層路徑 | 36.599 ms | 33.877 ms | 1.08× |
| 384 KiB ZIP 列表，原生 API | 3.790 ms | 3.853 ms | 0.98× |
| 384 KiB ZIP 列表，`rarc --json l` | 9.420 ms | 9.400 ms | 1.00× |
| 128 MiB ZIP 列表，原生 API | 45.009 ms | 0.722 ms | 62.36× |
| 128 MiB ZIP 列表，`rarc --json l` | 50.873 ms | 6.047 ms | 8.41× |
| 1.5 GiB ZIP 列表，原生 API | 594.624 ms | 67.788 ms | 8.77× |
| 1.5 GiB ZIP 列表，`rarc --json l` | 616.975 ms | 99.337 ms | 6.21× |

原生測試只計時資料夾樹建構或 ZIP 列表呼叫。CLI 測量包含啟動、JSON 產生與結果傳輸。ZIP 測試以固定種子生成有效的未壓縮 ZIP，並以 Python `zipfile` 核對名稱、大小和 CRC。兩個 CLI 的完整 JSON 逐位元組相同，原生測試的結果數量及校驗值也相同。1.5 GiB 的候選原生呼叫落在 0.761–196.112 ms，表中保留中位數。壓縮、解壓與 GUI 完整操作的耗時有各自的成本。

ZIP 列表與註解讀取會搜尋最多 65,557 bytes 的尾端區段，必要時另外讀取中央目錄。資料夾樹以父索引和區分大小寫的名稱查找節點，避免逐一掃描同層資料夾。實際 GUI 測試在同一 ZIP 中辨識 `Data` 與 `data`，並開啟 `docs/manual/readme.txt` 的預覽。 [ZIP 解析](../../src/core/zip_codec.cpp) · [資料夾樹](../../src/gui/gui_model.cpp)

## 在 Windows 重現

以下命令從含有本次變更的工作樹執行。需要 Python 3.12、MinGW-w64、CMake 和 Ninja，資料目錄應有至少 2 GiB 可用空間。

```powershell
$repo = (Get-Location).Path
$base = Join-Path $repo 'build/benchmark-base'
$before = Join-Path $repo 'build/benchmark-before'
$after = Join-Path $repo 'build/benchmark-after'
$linkFlags = '-DCMAKE_EXE_LINKER_FLAGS=-static -static-libgcc -static-libstdc++'
git worktree add --detach $base 2aac8cc428d18e46bb75aa993ccf352928685f55
cmake -S $base -B $before -G Ninja -DCMAKE_BUILD_TYPE=Release -DARCHIVER_BUILD_TESTS=OFF $linkFlags
cmake --build $before --target rarc archiver
g++ -std=c++20 -O3 -DNDEBUG -static -static-libgcc -static-libstdc++ "-I$base/include" "-I$base/src/gui" `
    "$repo/tests/benchmarks/archive_benchmark.cpp" "$before/CMakeFiles/archiver.dir/src/gui/gui_model.cpp.obj" `
    "$before/libarchiver_core.a" "$before/libarchiver_zlib.a" "$before/libarchiver_bzip2.a" `
    "$before/third_party/zstd/build/cmake/lib/libzstd.a" -lbcrypt -ladvapi32 -lshell32 -lshlwapi `
    -o "$before/archiver_benchmark.exe"
cmake -S . -B $after -G Ninja -DCMAKE_BUILD_TYPE=Release -DARCHIVER_BUILD_TESTS=OFF -DARCHIVER_BUILD_BENCHMARKS=ON $linkFlags
cmake --build $after --target rarc archiver_benchmark
py -3.12 -B tests/benchmarks/run_benchmarks.py `
    --baseline-rarc "$before/rarc.exe" --baseline-native "$before/archiver_benchmark.exe" `
    --candidate-rarc "$after/rarc.exe" --candidate-native "$after/archiver_benchmark.exe" `
    --work-dir "$repo/build" --output "$repo/build/benchmark-results.json"
```

輸出的 JSON 包含每次樣本、中位數與最近順位法的 p95。 [執行腳本](../../tests/benchmarks/run_benchmarks.py)

## 第二輪：編解碼、雜湊與檔案走訪

比較第一輪完成後的工作樹（此輪開始時複製的 `rarc.exe`）與此輪結果。環境同上：Windows 11 x64（22631）、Ryzen 9 3900X（24 執行緒）、MinGW GCC 16.2.0、Release 靜態連結。CLI 測量由 `tests/benchmarks/run_workloads.py` 執行：每組預熱一次，兩版交錯各取五次，表內為中位數，倍數是基準耗時除以候選耗時。讀取類工作負載使用基準版產生的同一批封存檔。

| 工作負載 | 基準 | 候選 | 速度倍數 |
| --- | ---: | ---: | ---: |
| 10,000 檔 ZIP 列表（`--json l`） | 165.3 ms | 44.9 ms | 3.68× |
| 10,000 檔 ZIP 測試（`--json t`） | 410.8 ms | 127.9 ms | 3.21× |
| 10,000 檔 ZIP 解壓 | 4,757.7 ms | 5,517.8 ms | 0.86× |
| 10,000 檔建立 ZIP | 5,424.5 ms | 398.2 ms | 13.62× |
| 256 MiB 單檔 ZIP 測試 | 1,240.4 ms | 719.4 ms | 1.72× |
| 256 MiB 單檔 ZIP 解壓 | 7,117.5 ms | 6,728.1 ms | 1.06× |
| 256 MiB 單檔建立 ZIP | 8,315.3 ms | 7,452.9 ms | 1.12× |
| 64 MiB AES-256 ZIP 測試 | 849.5 ms | 203.5 ms | 4.17× |
| 200 檔建立 AES-256 ZIP | 713.4 ms | 27.3 ms | 26.16× |
| 10,000 檔 TAR.GZ 列表 | 345.2 ms | 81.3 ms | 4.25× |
| 256 MiB TAR.GZ 測試 | 828.8 ms | 251.3 ms | 3.30× |
| 256 MiB TAR.GZ 列表 | 824.5 ms | 250.6 ms | 3.29× |
| 10,000 檔 TAR.GZ 解壓 | 5,084.9 ms | 4,132.1 ms | 1.23× |
| 256 MiB 建立 TAR.GZ | 3,616.9 ms | 3,474.9 ms | 1.04× |
| 10,000 檔建立 TAR | 6,115.0 ms | 623.0 ms | 9.82× |
| 256 MiB TAR 列表 | 549.9 ms | 396.7 ms | 1.39× |
| 256 MiB TAR.ZST 測試 | 749.7 ms | 722.6 ms | 1.04× |
| 256 MiB 建立 TAR.ZST | 5,296.2 ms | 5,232.9 ms | 1.01× |
| 64 MiB TAR.BZ2 測試 | 2,142.9 ms | 211.1 ms | 10.15× |
| 10,000 檔 TAR.BZ2 測試 | 1,165.8 ms | 137.5 ms | 8.48× |
| 64 MiB 建立 .bz2 | 4,335.2 ms | 528.6 ms | 8.20× |
| 64 MiB .bz2 測試 | 2,133.8 ms | 210.1 ms | 10.16× |
| 64 MiB 建立 .gz | 737.0 ms | 646.3 ms | 1.14× |
| 64 MiB .gz 測試 | 226.9 ms | 79.2 ms | 2.87× |
| 10,000 檔 CRC32（`h`） | 3,130.5 ms | 262.9 ms | 11.91× |
| 10,000 檔 SHA-256（`h`） | 3,296.2 ms | 272.6 ms | 12.09× |
| 256 MiB CRC32 | 593.1 ms | 101.6 ms | 5.84× |
| 256 MiB SHA-1 | 1,240.1 ms | 176.7 ms | 7.02× |
| 256 MiB SHA-256 | 1,036.2 ms | 182.2 ms | 5.69× |

沒有任何工作負載達到 100×。最高為 26.16×（小型加密 ZIP 建立），多數 CPU 密集工作落在 3–14×。上限如下：

- **寫入磁碟的工作**（解壓、建立大型封存檔）受 G: 磁碟與 Windows Defender 限制。測量期間該 NVMe 另有其他程序持續寫入，五次樣本彼此重疊：10,000 檔 ZIP 解壓基準 4.1–6.4 s、候選 3.8–5.7 s，中位數 0.86× 只是雜訊。改到 C: 交錯九次，兩版都約 5.0 s。以 C++ 直接寫 10,000 個 4 KB 檔案，`ofstream` 與 `CreateFileW` 都要約 3.2 s，也就是每檔約 0.32 ms 花在作業系統。平行寫入最多約 1.8×，但會改變寫入失敗或名稱重複時留下的部分結果，因此沒有採用。
- **單一壓縮串流**：256 MiB 單檔 ZIP 的 deflate/inflate、單一 member 的第三方 gzip 和單一 frame 的 zstd 都是 zlib/zstd 的序列工作。目前只有讀寫兩端的複製與 CRC 能省。
- **TAR 列表**：`l` 仍須讀入整個檔案並逐筆讀過資料區。跳過資料區要改 `src/core/tar_codec.cpp`，不在此輪範圍。

### 變更內容

- **bzip2 平行壓縮與解壓**：壓縮時重現 libbzip2 的 RLE1 區塊切割規則，各區塊以單區塊串流平行壓縮，再以位元拼接並重算合併 CRC，輸出與 libbzip2 逐位元組相同。解壓時在位元層級找出區塊與結尾標記，逐區塊平行解碼並核對合併 CRC。遇到任何不符預期的情況都退回原本的序列路徑。 [codecs](../../src/core/codecs.cpp)
- **gzip 多 member 平行解壓**：Archiver 每 4 MiB 寫一個 member。解壓時把 `1f 8b 08` 視為候選邊界，各段獨立 inflate；只有各段剛好首尾相接、覆蓋整個輸入時才採用，否則退回序列解碼。
- **硬體指令**：SHA-1 與 SHA-256 使用 SHA-NI，AES-256 CTR 使用 AES-NI，在執行時以 `cpuid` 偵測，不支援時使用原本的純 C++ 實作。CRC32 改用 zlib 的 `crc32`，數值與原本的查表法相同。
- **平行處理且依序輸出**：雜湊多個檔案、建立 ZIP 時的壓縮、ZIP 測試與解壓前的解碼，都以最多 256 MiB 或 4,096 項為一個視窗平行處理，再依原順序取用結果。發生錯誤時，依原順序第一個錯誤會在相同位置拋出。
- **目錄走訪**：以 `FindFirstFileExW`（`FindExInfoBasic`、`FIND_FIRST_EX_LARGE_FETCH`）重現 `recursive_directory_iterator` 的前序走訪順序，同時取得大小。MinGW 的 `fs::relative` 每項約 340 µs，10,000 檔要 3.4 s；這也是建立 TAR 達到 9.82× 的主因。遇到重新剖析點或任何錯誤時，整棵樹退回原本的 `std::filesystem` 路徑。
- **減少複製**：TAR 讀取改用指向解壓結果的唯讀串流，不再複製成 `std::string` 再建 `istringstream`；`.tar` 不再經過 `decompress_stream` 複製一次；ZIP 新增、刪除、改名、改註解時直接引用原封存檔中的資料；解壓輸出緩衝不再逐次歸零。ZIP 預覽單一項目只讀尾端、中央目錄與該項目。
- **其他**：`format_timestamp` 改用 `snprintf`（MinGW 的 `put_time` 每次約 15 µs，30 萬個時間戳記輸出逐字相同）；解壓時連續檔案共用同一父資料夾就不重複建立。
- **GUI 檔案清單**：排序改為排序索引，比較次序與 `std::sort` 原本對資料列做的完全相同，只是每次移動一個整數；名稱的 ASCII 小寫只預先算一次。每列的圖示、類型文字和是否為封存檔改為一次判斷。 [GUI 模型](../../src/gui/gui_model.cpp)

GUI 模型以 `archiver_benchmark` 新增的 `folder`、`flat`、`filter`、`summary` 模式測量，資料為 100 個資料夾、六種副檔名的合成項目。交錯各七次取中位數，兩版的列數與校驗值相同：

| 工作負載 | 基準 | 候選 | 速度倍數 |
| --- | ---: | ---: | ---: |
| 資料夾檢視，10,000 項 | 10.13 ms | 6.35 ms | 1.59× |
| 資料夾檢視，100,000 項 | 113.57 ms | 78.14 ms | 1.45× |
| 平面檢視依大小排序，10,000 項 | 8.11 ms | 5.79 ms | 1.40× |
| 平面檢視依大小排序，100,000 項 | 93.36 ms | 88.28 ms | 1.06× |
| 篩選 `*.txt;*.jpg`，10,000 項 | 6.04 ms | 4.87 ms | 1.24× |
| 篩選 `*.txt;*.jpg`，100,000 項 | 65.49 ms | 50.84 ms | 1.29× |
| 摘要統計，100,000 項 | 0.60 ms | 0.65 ms | 0.93× |

摘要統計沒有修改，差異在量測誤差內。

### 輸出一致性

- `run_workloads.py` 每次樣本都比對兩版輸出：`l`、`t`、`h` 的 JSON 逐位元組相同；`.gz`、`.bz2` 逐位元組相同；ZIP 除 DOS 時間與日期欄位外相同；TAR 解壓後除標頭 mtime 與檢查碼外相同；解壓出的樹與來源逐檔相同。加密 ZIP 每次使用隨機 salt，無法逐位元組比較，改為兩版互相解壓並與來源比對。
- bzip2 在等級 1、5、9 與 gzip 在等級 1、6、9 下，以全零、重複段、文字、隨機、極小、空白等輸入比對，全部與基準逐位元組相同並可還原。
- 214 個大小不一的檔案以 Python `hashlib` 與 `zlib` 核對 CRC32、SHA-1、SHA-256，沒有不符。AES-256 CTR 與 SHA 串流以 300 組隨機金鑰、長度和分段方式對照純 C++ 參考實作，沒有不符。
- 損壞的 ZIP（CRC 錯誤、本機標頭簽章錯誤、資料長度越界）與錯誤密碼，在 `x`、`t`、`preview` 下的錯誤訊息、結束碼與已解出的檔案數都與基準相同。

### 在 Windows 重現

```powershell
py -3.12 -I tests/benchmarks/run_workloads.py `
    --baseline-rarc build/benchmark-before/rarc.exe --candidate-rarc build/benchmark-after/rarc.exe `
    --work-dir build/workloads --output build/workload-results.json --samples 5 --warmups 1
build/benchmark-after/archiver_benchmark.exe folder 100000
```

資料目錄需要約 2 GiB 可用空間。第一次執行會以固定種子產生 10,000 個小檔與 256 MiB 大檔，並以基準版建立讀取測試用的封存檔。`--cases` 可用正規表示式只跑部分工作負載。寫入類工作負載對磁碟負載與防毒掃描敏感，應在閒置的磁碟上測量。 [工作負載腳本](../../tests/benchmarks/run_workloads.py)

## 整合後複驗

第二輪完成後，工作樹另外併入路徑安全檢查（解壓時拒絕經過既有連結的路徑）、ZIP 前置資料讀取、超過 65,535 筆時的 ZIP64 結尾記錄，以及寫入欄位的上限檢查。以下用併入後的執行檔對同一個基準執行檔重新量測，方法與第二輪相同，每組五個樣本。

| 工作負載 | 基準 | 整合後 | 速度倍數 |
| --- | ---: | ---: | ---: |
| AES-256 ZIP 200 個檔案，建立 | 694.7 ms | 26.0 ms | 26.72× |
| ZIP 10,000 個檔案，建立 | 5,336.4 ms | 384.8 ms | 13.87× |
| 雜湊 10,000 個檔案，CRC32 | 3,918.7 ms | 298.0 ms | 13.15× |
| 雜湊 10,000 個檔案，SHA-256 | 3,109.0 ms | 274.9 ms | 11.31× |
| tar.bz2 64 MiB，測試 | 2,135.9 ms | 220.7 ms | 9.68× |
| tar 10,000 個檔案，建立 | 4,463.5 ms | 506.1 ms | 8.82× |
| ZIP 10,000 個檔案，列表 | 190.4 ms | 48.4 ms | 3.94× |
| ZIP 10,000 個檔案，測試 | 438.3 ms | 136.6 ms | 3.21× |
| ZIP 單一 256 MiB 檔案，測試 | 1,252.4 ms | 729.3 ms | 1.72× |
| ZIP 單一 256 MiB 檔案，建立 | 6,573.9 ms | 6,633.5 ms | 0.99× |
| ZIP 單一 256 MiB 檔案，解壓 | 6,922.1 ms | 7,145.6 ms | 0.97× |

沒有任何工作負載達到 100 倍。寫入大量檔案或單一大型壓縮串流的操作維持在 1 倍上下。

解壓 10,000 個檔案另外以 11 個交錯樣本量測。ZIP 的基準樣本落在 3.9–6.3 秒、整合後落在 3.6–5.8 秒，中位數比為 0.93×。tar.gz 的中位數比為 0.98×。兩版的樣本範圍完全重疊，這個量測無法分辨路徑安全檢查的成本。

## Windows 建置驗證

MinGW GCC 16.2.0 Release 全新建置沒有警告，106 項 CTest 全部通過。另有一項建立 65,537 個檔案的測試預設停用，需手動執行。

Clang 23.1.7 AddressSanitizer 建置同樣通過 106 項 CTest，沒有任何 ASan 報告，CLI 測試執行的 `rarc` 與 `archiver` 也是 ASan 建置。屬性測試另以種子 7、20 倍迭代在 ASan 下通過，停用的 65,537 個檔案測試也在 ASan 下手動執行通過。建置使用 x64 Visual C++ 2022 環境的 `clang-cl`、Release CRT、`/fsanitize=address /Oy-` 和 C++ 的 `/EHsc`。GoogleTest 需以相同旗標建置，否則連結時 `annotate_string` 不相符。連結明確帶入 `clang_rt.asan_dynamic-x86_64.lib` 與 `/WHOLEARCHIVE:clang_rt.asan_dynamic_runtime_thunk-x86_64.lib`，採用 `/OPT:NOLLDTAILMERGE` 與 `/MANIFEST:NO`。建置與執行時 LLVM 的 ASan DLL 目錄須排在 `PATH` 最前面，否則會載入 Visual C++ 附帶的版本而無法啟動。ASan 執行使用 `halt_on_error=1`。

Linux 建置與測試由 GitHub Actions 驗證。
