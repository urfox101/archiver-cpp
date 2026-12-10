# Archiver 不變量與驗證範圍

本文件以 `2aac8cc428d18e46bb75aa993ccf352928685f55` 為比對基準。證明腳本先確認每個模型的前提有解，再用 Z3 搜尋違反定理的情況。搜尋回傳 `unsat` 時，定理在指定範圍內成立。標記為反例的查詢須回傳 `sat`，並輸出符合條件的值。資料表檢查直接讀取目前工作樹。C++ 回歸測試用來驗證正式程式路徑是否遵守上述契約。

本文用語：「SMT 證明」指 Z3 在所述完整域回傳 `unsat`；「窮舉」指逐一檢查所述有限域的每個值，只對該有限域成立；「隨機測試」使用固定種子，屬於測試而非證明。模型只有與程式碼相符時才構成程式碼的證據，因此腳本以 `require_source` 確認每個被建模的原始碼片段仍原樣存在；修改那些行會讓腳本失敗，必須重新核對模型。基準版反例都已在基準版程式上實跑重現，修正後的版本再跑同一組輸入。

## 重現

驗證需要 Python 3 和釘選的 Z3 Python 套件，以下命令以已驗證的 Python 3.12 為例。依賴來自 [PyPI 的 z3-solver 4.15.4.0](https://pypi.org/project/z3-solver/4.15.4.0/)，安裝在專案的 `build/proof-venv` 隔離環境。正式建置、安裝程式與套件使用原有相依性。

Windows PowerShell

```powershell
py -3.12 -m venv build/proof-venv
& build/proof-venv/Scripts/python.exe -m pip install --index-url https://pypi.org/simple -r tests/formal/requirements.txt
& build/proof-venv/Scripts/python.exe -B tests/formal/verify_invariants.py
```

Linux

```sh
python3 -m venv build/proof-venv
build/proof-venv/bin/python -m pip install --index-url https://pypi.org/simple -r tests/formal/requirements.txt
build/proof-venv/bin/python -B tests/formal/verify_invariants.py
```

任一查詢符合的結果有誤、求解逾時、被建模的原始碼已變更或資料表違反條件，腳本會以非零結束碼停止。`python -B` 可略過 Python 快取檔。

窮舉與隨機測試位於 [tests/unit/test_invariants.cpp](../../tests/unit/test_invariants.cpp)，測試名稱以 `Invariant` 開頭，建置後以 `ctest --test-dir <建置目錄> -R Invariant` 執行。

## 已建模的契約

| 範圍與實作 | 定理及前提 | 實作驗證邊界 |
| --- | --- | --- |
| [ZIP 中央目錄位置](../../src/core/zip_codec.cpp) | (22 ≤ F ≤ 2^{63}-1)。位移 p 非負，且註解長度是 16-bit 無號數。`p + 22 + comment = F` 的所有位置都在檔案最後 `min(F, 65,557)` bytes。平移到尾端緩衝區後，長度判斷、固定欄位可讀性及候選順序維持，因此由檔尾向前找到的第一筆相同。 | 假設讀取期間檔案內容固定且 I/O 成功。實作應測試讀取檔尾、中央目錄和不同長度的註解。 |
| [ZIP 範圍](../../src/core/zip_codec.cpp) | 對完整 64-bit 無號域，`offset <= size && length <= size - offset` 等價於以 65-bit 相加後比較。中央目錄位址平移不改變記錄長度判斷。16-bit 的三個可變長度欄位使記錄長度至少 46 bytes。每筆通過驗證的記錄都向前推進，且其固定標頭、名稱、額外欄位和註解均在有效範圍。 | 依賴簽章讀取位於固定標頭範圍內。資料內容與 ZIP64 EOCD 相容性需由解析器測試或獨立支援驗證。目前讀取端以 `contains_range` 檢查中央目錄，不再做 32-bit 相加。 |
| [ZIP 整數欄位](../../src/core/zip_codec.cpp) | 對所有 16-bit 與 32-bit 無號值，先依小端序取出 bytes，再以原位移與 OR 組合可還原原值。 | 若寫入前從更寬型別縮窄，呼叫端仍須保證欄位可表示；寫入端目前沒有這項保證，見下方仍存在的反例。 |
| [GUI 資料夾樹](../../src/gui/gui_model.cpp) | 每個元件非空且不含 `/` 時，完整相對路徑可依唯一的最後一個分隔符拆回原父路徑和元件。父路徑為空時只輸出元件。以 Unicode 字元模型逐一對映 byte 值時，等價性同樣成立。新增節點的父索引小於新索引且先前節點不變，故沿父鏈必終止；按索引降冪整理時子節點先於其父節點。 | 實作以父索引及區分大小寫的原始元件查找，並維持原始路徑切分行為。同一鍵至多一個節點。排序、重複與隱含資料夾可由實作差分測試驗證。 |
| [TAR 對齊及 PAX 長度](../../src/core/tar_codec.cpp) | 對可表示的資料長度，`(512 - (size mod 512)) mod 512` 在 `[0, 511]`，以數學整數相加可對齊至 512 bytes。假設 `body + 20` 可表示，PAX 產生器的十進位長度迭代 `length := body + digits(length)` 是區間 `[body+1, body+20]` 的單調自映射。從下界開始，直到固定點前皆嚴格增加，因此最多嚴格增加 19 次。 | PAX 解碼及 callback 消費行為由下列各列與實測涵蓋。 |
| [TAR 跳過內容](../../src/core/tar_codec.cpp) | SMT 證明，完整 64-bit 域：`read_tar_stream` 以 uint64 算出的 `pad` 小於 512，且以 65-bit 精確算術 `size + pad` 對齊 512。讀取端改為 `skip_bytes(entry_size); skip_bytes(pad);`，不再計算可能回繞的 `entry_size + pad`。跳過迴圈每步 `0 < r ≤ n` 時 `n - r` 嚴格遞減且不回繞。 | 基準版以 PAX `size=18446744073709551615` 讓和回繞為 0，資料區被當成下一個標頭，`rarc l` 列出夾帶的 `smuggled.txt`。現在回報「unexpected EOF inside TAR entry」，bsdtar 同樣拒絕。回歸測試 `InvariantTar.PayloadAndPaddingAreSkippedWithoutWrappingSum`。 |
| [TAR 數值欄位](../../src/core/tar_codec.cpp) | SMT 證明，12-byte base-256 欄位的全部內容：每次左移前檢查 `val ≤ (2^{64}-1) >> 8`，欄位被接受 ⇔ 96-bit 精確值小於 (2^{64})，且接受時結果等於精確值。基準版只保留低 64 bit，(2^{64}) 解析為 0（SMT 證人，並以 `rarc l` 重現夾帶項目）。`th.mode` 縮窄為 32 bit 不影響結果，因寫入端只保留 `mode & 07777`（SMT）。 | 大小欄位溢位時拋出格式錯誤；mtime 溢位或超過 `INT64_MAX` 時取 0；校驗和欄位溢位視為校驗失敗。GNU 負數 base-256 值（首 byte `0xFF`）在 12-byte 欄位一律溢位而被拒絕。回歸測試 `Base256FieldsThatOverflowUint64AreRejected`。 |
| [PAX 記錄框架](../../src/core/tar_codec.cpp) | SMT 證明，完整 64-bit 域：記錄被接受的條件 `prefix < rec_len ≤ size - pos`（`prefix` 為長度數字加空格）使 `pos` 嚴格前進、不超過 `size`、加法不回繞，`size - pos` 是遞減的排序函數，因此迴圈必終止；值切片與換行索引都在 payload 內。基準版條件 `pos + rec_len > size` 在 16 MiB 上限內仍可回繞到 `pos` 之前（SMT 證人）。 | 基準版實跑 `rarc l` 遇到長度 (2^{64}-pos) 的記錄時無窮迴圈。另要求長度數字後緊接空格、記錄以換行結尾、`size` 值完整為十進位數字；不合格記錄之後的屬性被忽略，與 bsdtar 的「Ignoring malformed pax attribute」一致。回歸測試 `PaxRecordLengthCannotMoveTheCursorBackwards`；隨機測試 `RandomPaxPayloadsTerminate`（種子 20261211，20,000 筆）。 |
| [PAX 大小的適用對象](../../src/core/tar_codec.cpp) | 僅回歸測試，未形式化：PAX `size` 只套用於下一個檔案項目，`x`、`g`、`L`、`K` 標頭一律使用自己的 ustar 大小欄位。 | 基準版在 `size=1024` 的 `x` 標頭後接第二個 `x` 標頭時，把 1024 當成第二個標頭的長度並回報校驗錯誤。Python `tarfile` 把此檔讀成 1024 bytes 的 `renamed.txt`，現在結果相同。GNU `K`（長連結名稱）改為略過，本程式不建立連結。回歸測試 `PaxSizeAppliesToTheNextFileNotToMetadataHeaders`。 |
| [TAR 寫入時間](../../src/core/tar_codec.cpp) | SMT 證明：依 `write_octal` 展開的 11 位八進位欄位對所有 `v < 8^{11}` 可由 `parse_octal` 還原；每個正的 mtime 不是放得進 ustar 欄位，就是觸發 PAX `mtime` 記錄。基準版把 (8^{11}) 寫成 0（SMT 證人與基準版實跑）。 | 隨機測試 `WriterKeepsEveryNonNegativeMtime`（種子 7，5,000 個值加邊界）。負 mtime 仍寫成 0，不往返。 |
| [TAR 預覽長度](../../src/core/archive_ops.cpp) | 以 `limit - kept` 算剩餘容量。若已保留 `min(consumed, limit)` bytes，加入 `min(chunk, limit - kept)` bytes 會維持該不變量，`truncated` 等價於累計 bytes 大於上限。此歸納步包含上限 0 和 64-bit `SIZE_MAX`。 | 證明涵蓋保留長度與截斷標記，內容前綴仍需由實作測試確認。目前程式已使用減法容量。 |
| [路徑名稱正規化](../../include/archiver/types.hpp) | Z3 字串理論，長度不限：`norm_entry_name` 以單一迴圈剝除前導的 `./` 或 `/` 記號，結束時其餘部分不以兩者開頭；再刪去尾端 `/` 後，結果仍不以 `/` 或 `./` 開頭、不以 `/` 結尾且不含 `\`，因此第二次呼叫的每個迴圈條件都不成立而原樣傳回。窮舉：長度 ≤ 9、字母 {`a` `.` `/` `\`} 的 349,525 個字串，實際函式皆冪等。 | 基準版實跑 `/./a` → `./a` → `a`。呼叫端為 archive_ops 與 zip_codec 的選取、刪除、改名、預覽查找，GUI 樹與 `--prefix`；差異只出現在名稱以 `/` 和 `./` 交錯開頭時，現在直接得到較短的正規形式。內部的 `a/./b` 仍不處理。回歸測試 `NormEntryNameIsIdempotentAndCanonical`。 |
| [解壓路徑](../../src/core/tar_codec.cpp) | 窮舉：長度 ≤ 6、字母 {`a` `.` `/` `\` `:` `C`} 的 55,987 個字串，`safe_join` 的詞法部分與規格等價：接受 ⇔ 非空、無 NUL、不以 `/` 或 `\` 開頭、無磁碟代號、無 `..` 元件、無含 `:` 的元件，且至少一個非空非 `.` 元件；接受時相對於 dest 的元件恰為規格元件，不含根也不含 `..`。另加檔案系統條件：dest 之下已存在的前綴若為符號連結、junction 或其他名稱代理重新解析點即拒絕。 | 基準版實跑：dest 內預先存在指向外部資料夾的 junction `link` 時，`rarc x` 在 replace、skip、rename 三種模式都把 `link/escaped.txt` 寫到 dest 外。現在 replace 回報「unsafe archive path blocked」，skip 與 rename 視為衝突。回歸測試 `ExtractionDoesNotWriteThroughExistingLinks`。檢查與寫入之間仍有時間差，若另一程序同時在 dest 內建立連結仍可能被利用；dest 本身及其上層不檢查。每個項目最多多做與元件數相同次數的屬性查詢，ZIP 解壓會呼叫 `safe_join` 兩次。Windows 11 22631 實測：資料夾內的 `CON`、`NUL`、`AUX`、`COM1`、`nul.txt` 建立為一般檔案，尾端句點或空白只造成名稱別名（`a.` 與 `a` 相同），都沒有離開 dest；較舊的 Windows 未驗證。 |
| [合併與覆寫](../../src/core/overwrite.cpp) | 僅回歸測試：`is_dir_no_follow` 先以 `probe_link` 排除連結。MinGW 的 `symlink_status` 把 junction 報成資料夾，基準版因此在 skip、rename 合併時進入 junction。 | junction 現在視為衝突：skip 計入略過，rename 改名為 `link (2)`，replace 回報「a file blocks the folder」。與上一列共用回歸測試。 |
| [篩選一致性](../../src/core/overwrite.cpp) | 窮舉：最多 4 個元件、元件取自 {空、`.`、`a`、`b`、`a.txt`}、以 `/` 或 `\` 連接的 5,555 個名稱，乘上 9 個遮罩，`entry_matches_mask` 的結果只取決於解壓實際寫出的路徑（切分後去掉空元件與 `.`）。 | 基準版實跑：`tar -C dir .` 產生的 `./docs/a.txt`，`rarc l --include docs/a.txt` 不列出，`rarc x --include docs/a.txt` 卻會解出。回歸測試 `ListAndExtractFiltersAgree` 比對 5 個遮罩的列表結果與實際解出的檔案。 |
| [改名切分](../../src/core/overwrite.cpp) | 隨機測試（種子 11，20,000 筆）：`split_name_for_rename` 的 `stem + ext` 等於原名，改名候選 `stem (2)ext` 與原名不同。 | 由字串切分的寫法可直接看出 `stem + ext` 為原名；此列只是測試。 |
| [CLI 選項終止符](../../src/core/cli_compat.cpp) | 窮舉：10 個記號、長度 ≤ 5 的 111,111 個序列，`normalize_switches` 的輸出與參考語意完全相同；第一個位於選項位置的 `--` 之後的參數全數逐字保留，`positional()` 為真且不會被 `option()` 認定；`--json` 只在選項位置生效；值選項的下一個參數逐字保留。資料表檢查：[CLI](../../src/cli/rarc_main.cpp) 中所有 `cl.option` 名稱（17 個）都在 `kValueOptions`，且不再有 `starts_with("-")` 或 `args[i] ==` 的直接判斷，所以每個命令都只透過感知終止符的存取函式分類參數。 | 基準版實跑：`rarc h -- -notes.txt` 與 `rarc c -- out.tar -notes.txt` 回傳 2；`rarc h -- --json` 被當成 JSON 旗標；`comment set x.zip --message -tfoo` 的值被改寫（`--message` 不在值選項表）。GUI 入口 `archiver -- -name.zip` 現在也以路徑開啟（回歸測試 `GuiTerminatorMakesTheRestPaths`）。正規化後的 `args` 依 [相容性測試](../../tests/unit/test_compat.cpp) 的既有契約不保留 `--`，邊界改由 `positional_from` 傳遞。 |
| [argv 原樣到達](../../src/cli/rarc_main.cpp) | 資料表檢查：`rarc_main.cpp` 宣告 `int _dowildcard = 0;`，停用 MinGW CRT 在 `main` 之前展開萬用字元。 | 基準版實跑：在含 `configure.log` 的目錄執行 `rarc h "*.log"` 會計算 `configure.log`，`rarc l a.tar "*.tar"` 的遮罩被換成本機檔名。整合測試 `SevenZipStyleSwitchesAndFlatExtract` 在 ctest 工作目錄有 `*.log` 時原本失敗，現在通過。GUI 使用 `WinMain`，不受影響。 |
| [建立能力](../../include/archiver/types.hpp) | 逐一列舉 12 種格式：`can_create(f)` ⇔ `create()` 成功，失敗時一律為 `Unsupported`；每個可建立的格式都能以輸出名稱指定（`static_assert`）。資料表檢查：`can_create` 為真的集合等於 [建立流程](../../src/core/archive_ops.cpp) 的分派集合 {Zip} ∪ `is_single_supported` ∪ `is_tar_family`，且都在 `compress_stream` 的 case 中；GUI 格式清單是其子集合。 | 基準版 `can_create` 對 7z、tar.xz、xz 為真。`parse_writable_format` 與 `writable_formats` 仍接受 7z、xz 名稱（另一組屬性測試要求名稱可解析），實際建立由 `can_create` 把關，錯誤訊息為「cannot create 7z」。新增 `zstd`、`tar.zstd` 名稱。回歸測試 `CanCreateTellsTheTruth`。 |
| [SVG 驗證](../../src/gui/icon_pack.cpp) | 窮舉：8 個記號、長度 ≤ 6 的 299,593 份文件，驗證結果等於參考巢狀規則：單一 `svg` 根、起訖標籤同名且後進先出、根之外只有空白與註解。另有屬性重複、未加引號、缺分隔、值含 `<`、未宣告實體、註解含 `--`、多個根、控制字元與大小寫的個別案例。資料表檢查：23 個內建 SVG 以 expat 解析為合法 XML 且根為 `svg`；C++ 測試確認全部通過新驗證器。 | 基準版實跑 `<svg><path></svg>` 通過。新規則是 Direct2D SVG 解析器需要的結構子集，不檢查命名空間、DTD 內部子集與屬性值語意；GDI+ 後備解析器較寬鬆。實際繪製仍需 Windows 測試。 |
| [預覽文字](../../src/core/preview_util.cpp) | SMT 證明，所有位元組值：UTF-8 掃描表（首位元組與第二位元組範圍）對 2、3、4 位元組序列的接受條件與 Unicode 3.9 定義相同；UTF-16 代理對單射映到 U+10000..U+10FFFF。窮舉：所有 1、2 位元組輸入與 16 個邊界首位元組的 3 位元組輸入（1,114,112 筆）分類與定義相同；U+0001..U+10FFFF 每個純量值編碼的每個前綴在截斷時仍為文字，顯示停在字元邊界；所有 UTF-16 碼元（兩種位元組序）與全部 1,048,576 個代理對都解成合法 UTF-8。 | 基準版實跑：截斷落在多位元組字元中間時退為十六進位；UTF-8 BOM 後接無效位元組仍標為文字；U+1F600 解成 CESU-8 `ED A0 BD ED B8 80`。孤立代理改為 U+FFFD；NUL 只可能來自 UTF-16 解碼。 |
| [JSON 整數](../../include/archiver/utils.hpp) | SMT 證明：不大於 (2^{63}-1) 的 uint64 以 int64 儲存時值不變；更大的值改存 double，符號正確。 | 基準版實跑：ZIP64 項目大小 (2^{63}) 時 `rarc --json l` 輸出 `-9223372036854775808`，現在輸出 `9.22337203685478e+18`。隨機測試（種子 3，20,000 個值）。大於 (2^{63}) 的值只有 double 精度（輸出 15 位有效數字）；需要精確值時須改由 [JSON 輸出](../../src/core/utils.cpp) 支援。 |
| [SHA-256 串流](../../src/core/hash.cpp) | 填入資料時每步消費正數 bytes 且緩衝區維持一個 block 以內。所有 64 種尾端殘量都可加入標記、最多 63 個零及 8-byte 長度欄位，使輸出區塊對齊。原始長度小於 (2^{61}) bytes 時，乘八的結果可用 64-bit 表示。 | 雜湊壓縮函數、與其他工具互通及任意資料分段的結果由測試與已知答案驗證。 |
| [工作執行緒數](../../src/core/archive_ops.cpp) | 任何整數解析結果、硬體回報的 0 或正整數，都使回傳結果落在 `[1, 64]`。 | 模型涵蓋剖析後的整數值；環境變數文字的接受規則依現行實作。 |

腳本另外窮舉檢查 [副檔名對照表](../../include/archiver/types.hpp) 的唯一性與先後順序，以及 [圖示目錄](../../src/gui/icon_pack.cpp)、[Windows 資源腳本](../../src/gui/resources.rc.in) 和 [預設主題清單](../../assets/icons/default/pack.json) 的鍵名、資源 ID、檔案存在性與小尺寸 PNG 標頭。這些檢查以工作樹內的實際資料為準，Windows 載入與繪製仍由應用程式測試涵蓋。

## 基準版反例的現況

| 假設 | 基準版證據 | 現況 |
| --- | --- | --- |
| 中央目錄的結束位址可先用 32-bit 相加 | SMT 證人為位移 `4,294,967,292` 和長度 `8`。 | 讀取端已改用範圍檢查，見「ZIP 範圍」。 |
| TAR 預覽可接受最大的 `size_t` | SMT 證人顯示 `max_bytes + 1` 在上限時回繞。 | 已用減法容量，見「TAR 預覽長度」。 |
| TAR 負載長度與填補可直接用 `uint64_t` 相加 | SMT 證人 `size = UINT64_MAX`、`pad = 1`。 | 已修正並證明，見「TAR 跳過內容」。 |
| 路徑名稱正規化具冪等性 | `/./a` → `./a` → `a`。 | 已修正並證明，見「路徑名稱正規化」。 |
| `--` 後的 CLI 文字會一路維持位置參數 | `rarc h -- '-notes.txt'` 回傳 2。 | 已修正，所有命令都經窮舉與資料表檢查，見「CLI 選項終止符」。 |
| SVG 驗證通過即代表整份 XML 正確 | `<svg><path></svg>` 通過。 | 已修正，見「SVG 驗證」。 |
| `can_create` 對應目前內建編碼器的能力 | `can_create(Format::SevenZ)` 為真。 | 已修正，見「建立能力」。 |
| ZIP 的目錄判斷在所有操作一致 | 列表與解壓以尾端斜線或 DOS 目錄屬性判斷，測試、改名與預覽只看尾端斜線。 | 測試與預覽已改用相同判斷。改名仍依名稱形狀決定是否補斜線，項目的目錄屬性原樣保留。 |

## 仍存在的反例

以下項目在不變量盤點時位於未修改的檔案，之後於整合階段處理，各列的最後一欄是目前狀態。另外，ZIP 讀取新增一條規則：中央目錄結尾與結尾記錄之間有間隔、原位移處沒有目錄簽章而平移後有時，將間隔視為前置資料長度並加到每筆本地標頭位移（`cd_offset + cd_size ≤ 2^{33}` 不回繞，平移後的位置小於結尾記錄位移）。此規則由屬性測試 `PrependedDataWithoutAdjustedOffsetsIsStillReadable` 驗證，未建立 SMT 模型。

| 假設 | 證據 | 影響範圍 |
| --- | --- | --- |
| ZIP 的 EOCD 項目數等於中央目錄記錄數 | 基準版實跑 `rarc c out.zip src`，`src` 含 65,537 個空檔案：EOCD 的兩個 16-bit 計數都寫成 `2`。 [ZIP 寫入](../../src/core/zip_codec.cpp) | 已修正。超過 65,535 筆時寫入 ZIP64 結尾記錄與定位記錄，16-bit 計數寫 `0xFFFF`。Python 3.12 `zipfile` 讀到 65,538 筆且 `testzip()` 無錯誤。回歸測試 `DISABLED_ZipWithMoreThan65535EntriesWritesZip64EndRecord` 需約半分鐘，須手動執行。 |
| ZIP 寫入的大小與位移可用 32-bit 表示 | 程式碼比對：基準版 `serialize_zip` 以 `static_cast<std::uint32_t>` 寫入位移與大小，超過 4 GiB 時以 (2^{32}) 為模回繞。 [ZIP 寫入](../../src/core/zip_codec.cpp) | 已加防護：位移、大小超過 `UINT32_MAX` 或名稱、額外欄位超過 65,535 bytes 時，寫入前以 unsupported 錯誤拒絕。實跑 `rarc c out.zip` 於 4,311,744,512 bytes 的檔案：結束碼 1，訊息指出需要 ZIP64，沒有留下輸出檔。回歸測試 `ZipRewriteRefusesSizesThatNeedZip64` 以 ZIP64 額外欄位宣告 (2^{32}+5) bytes 的項目模擬，確認加註解、改名、加入都以 unsupported 結束且原封存檔逐位元組不變。位移超過 4 GiB 的分支（多個項目合計超過 4 GiB）沒有實跑。仍不支援寫入 ZIP64 大小欄位。 |
| 輸入檔可一次讀入 | 實跑：Windows 上 2,306,867,200 bytes 的輸入檔，建立 ZIP 與 tar.zst 都回報 `failed reading file`；2,097,152,000 bytes 可以。C 執行階段的單次讀寫上限為 `INT_MAX` bytes，而整檔讀寫以一次呼叫完成。此限制在 `2aac8cc` 就存在。 [讀寫輔助](../../src/core/codecs.hpp) | 已修正。整塊讀寫改為每次最多 (2^{30}) bytes。2.2 GiB 的檔案可建立 ZIP 與 tar.zst、通過測試，解壓結果與原檔逐位元組相同，Python 3.12 `zipfile` 讀到相同大小且 `testzip()` 無錯誤。回歸測試 `InvariantChunkedIo.BoundedCallsTransferTheSameBytes` 以小上限窮舉 7 種長度與 5 種上限。 |
| ZIP 的目錄判斷在所有操作一致 | 程式碼比對：基準版 `zip_test`、`zip_rename` 與 `zip_read_entry` 只看尾端斜線。 [ZIP 操作](../../src/core/zip_codec.cpp) | `zip_test` 與 `zip_read_entry` 已改用尾端斜線或 DOS 目錄屬性 `0x10`。基準版對只有屬性標為目錄的項目回報測試 2 個檔案，現在回報 1 個。回歸測試 `ZipDirectoryAttributeMeansFolderForEveryOperation`。 |
| `normalize_switches` 冪等 | `{"--", "-m3"}` 正規化為 `{"-m3"}`，再正規化得到 `{"-l", "3"}`。 [屬性測試](../../tests/unit/test_properties.cpp) | 契約已定為輸出不保留 `--`，邊界記在 `positional_from`。把 `--` 放回邊界再正規化，引數、邊界與 JSON 旗標不變，由 `SwitchNormalisationIsIdempotentAcrossTheTerminator` 以固定種子測試（屬測試，不是證明）。 |

## 待獨立驗證的契約

| 範圍 | 尚需證據 |
| --- | --- |
| ZIP/TAR 寫入欄位、CRC 及保存既有資料 | 驗證 ZIP 寫入的 ZIP64 行為、TAR/PAX 長度與名稱和其他工具互通，以及不同壓縮函式庫的資料完整性。含 NUL 的 TAR 名稱不往返，現有呼叫端的名稱來自檔案系統，不會出現 NUL。 |
| 解壓路徑與覆寫策略 | 詞法約束已窮舉於有限字母，連結檢查只涵蓋解壓開始前已存在的連結。同時更動 dest 的程序、網路磁碟與其他平台的保留名稱須在隔離環境驗證。 |
| 批次、取消與同步作業 | 忽略、重新命名、取代、跨檔案系統移動、失敗重試及輸入輸出指向同一檔案等情境需故障注入。發生第一次移動錯誤後，部分替換流程會先移除舊檔，再重試移動；因此無法從函式名稱推導所有失敗都會保留舊檔。 |
| TAR 讀取回呼 | 消費單一 payload 的順序預期是同步呼叫一次，回傳後函式繼續讀後續記錄。重複消費或儲存回呼須有明確的 API 約束。 |
| GUI 摘要、篩選、排序及圖示繪製 | 核對整數加總與顯示比例的界限、特定 Unicode/大小寫及所有排序欄位，並對實際 Windows 資源載入、Direct2D 繪製與版面做整合檢查。 |
| Windows Explorer 和安裝程式 | 舊項目清理、命令歸屬、符號化參數及使用者既有檔案關聯需在拋棄式 Windows 環境驗證。 [安裝測試](../../packaging/windows/test-installer.ps1) |
