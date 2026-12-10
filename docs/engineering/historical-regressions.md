# Archiver 歷史回歸測試

盤點基於 `2aac8cc428d18e46bb75aa993ccf352928685f55`。已檢查 19 個可達提交（含 11 個非合併提交）、PR #1–#7 和五份發行說明。Git 歷史從 C++ 版本匯入開始，匯入前的改動沒有逐筆缺陷紀錄。

| 來源 | 修正的行為 | 性質與入口 |
| --- | --- | --- |
| `48297cf`、PR #2 | Windows 煙霧測試的 PowerShell 寫檔參數繫結錯誤 | `InstallerRoundTripPreservesFixtureNamesAndBytes` 及安裝測試遍歷空白、括號、空檔與含 NUL 的內容，要求檔名和每個位元組往返一致 |
| `c0909c3`、PR #3 | `rarc` 版號原先寫死，單檔 `.zstd` 別名曾無法識別，Explorer 改讀寬字元參數 | `QuotedExecutablesPreserveExitCodesAndStreams` 比對 CMake 的實際版號及兩組說明與版本參數。 `ZstandardAliasesPreserveTheStemAndFormat` 測試三種檔名與五個別名，包括複合副檔名。安裝測試以含中文、空白及括號的檔名執行登錄中的命令 |
| `1d1ee18`、PR #3 | 全機舊版移除後可能保留使用者的舊串接選單 | 安裝測試先建立兩種新版不註冊的舊關聯與命令，要求升級後兩者都消失。同帳戶下，舊解除安裝程式也會清理這些鍵。跨帳戶補救路徑的獨立測試為 `NOT_RUN`。 [舊版解除安裝動作](https://github.com/stevenke1981/Archiver/blob/v0.7.1/installer/archiver.iss#L112-L114) · [舊版登錄清理](https://github.com/stevenke1981/Archiver/blob/v0.7.1/gui/src/shell.rs#L170-L210) |
| `1d1ee18`、PR #3 | Explorer 解除註冊途中失敗後要能重試 | 安裝測試的 `-ExerciseUnregisterFailures` 分別阻擋一個關聯值與開啟命令的刪除。檢查其他項目仍可清理、所有權標記保留、還原權限後重試會清除剩餘值，且再次重試成功。測試使用同一個已開啟的權限控制代碼在 `finally` 還原存取規則 |
| `20e13fa`、PR #5 | 雙擊或 Explorer 啟動彈出主控台，修正後仍須保留 CLI 使用方式 | `WindowsExecutable.GuiAndCliUseTheirExpectedPeSubsystems` 直接比對兩個執行檔的 PE 子系統。 `QuotedExecutablesPreserveExitCodesAndStreams` 同時讀標準輸出管線和標準錯誤檔，覆蓋成功及錯誤路徑 |
| `c78e4c8`、PR #6 | Windows 的 CLI 測試執行檔引號和標準錯誤處理失敗 | `QuotedExecutablesPreserveExitCodesAndStreams` 將兩個執行檔複製到含空格和 `&` 的目錄，對兩組說明參數與錯誤輸入檢查退出碼及輸出通道 |
| `ebe57ce`、PR #7 | 舊獨立命令須依完整命令確認所有權，雜湊標籤為 `CRC / SHA` | 安裝測試遍歷登錄的檔案、資料夾與封存類型，交替使用目前或先前路徑，要求重複註冊維持相同結果。另驗證同名第三方執行檔與同路徑不同參數的項目在註冊與解除安裝後都維持原值 |
| `ebe57ce`、PR #7 | 小尺寸圖稿須符合宣告尺寸，可與一般 PNG、SVG 混用 | `ValidatesBundledPngSlotsAndBoundsDimensions` 驗證邊界及截斷。 `VariantsRequireTheirDeclaredResolution` 遍歷 16、20、24 px 的所有宣告與實際尺寸配對。 `ExportsAndReloadsMixedIconSlots` 檢查所有圖示插槽和各尺寸的匯出、重讀與省略狀態 |
| `b93cc49`、PR #7 | 發行說明曾把 `-t`、`-mx` 列進解壓縮用法 | `ReleaseNotesDistinguishCompressionAndExtractionSwitches` 檢查歷史說明及實際執行檔，遍歷兩個壓縮命令與三種等級參數寫法，確認建立與加入可接受並且平面解壓縮會明確拒絕 |
| 此次盤點 | 平行 CTest 中，多個 CLI 測試行程爭用同一暫存目錄，並可能因 JSON 欄位缺失而崩潰 | 各測試以目錄建立成功取得獨佔工作區，且先確認必要 JSON 欄位及型別。以 `ctest --test-dir build --parallel 4 --output-on-failure` 重現並驗證 |

Windows 安裝測試需要獨立、提升權限的 x64 測試機和所列舊版安裝程式。一般 CTest 不會改動系統安裝或 Explorer 登錄。若要執行權限錯誤重試案例，在該測試機執行安裝測試時加入 `-ExerciseUnregisterFailures`。

## 屬性測試對照

`tests/unit/test_properties.cpp` 把上表的缺陷（以及目前工作樹中尚未提交的修正）從幾組手選輸入推廣成「對一整類輸入都必須成立」的規則。產生器使用固定種子的 `std::mt19937_64`，覆蓋空輸入、零長度檔案、含空白、括號、`&`、中日韓與其他非 ASCII 文字的名稱、以 `-` 開頭、100 字元以上、僅大小寫不同、深而寬的目錄樹、16、32、64 位元欄位的最大值與接近最大值、各種長度的 ZIP 註解，以及複合副檔名和別名。失敗時會逐步縮小輸入，並印出種子、迭代編號和最小的失敗案例。

環境變數：

- `ARCHIVER_PROPERTY_SEED`：基礎種子，預設 `0x5EEDC0DE`。每個測試再與自己的名稱混合，所以各測試互相獨立。
- `ARCHIVER_PROPERTY_ITERATIONS`：基礎迭代次數，預設 100。各測試取其中固定的百分比，設為 2000 即為 20 倍。

重現：`ARCHIVER_PROPERTY_SEED=<種子> archiver_unit_tests --gtest_filter=Property*`。每個屬性使用自己的獨占暫存目錄，可在 `ctest --parallel` 下同時執行。

| 缺陷來源 | 推廣後的規則 | 屬性測試（`Property*`） |
| --- | --- | --- |
| `c0909c3`、PR #3：`.zstd` 別名與複合副檔名 | 任何別名、任何 ASCII 大小寫、任何主檔名與目錄，格式取最長的符合尾碼，主檔名恰為尾碼之前的部分；沒有主檔名的名稱不是封存檔；單檔格式以任何別名拼法建立後，列出、測試、預覽、解壓縮都回到同一主檔名和位元組 | `FormatDetection.DetectionAndStemAgreeWithSuffixOracleForEveryAliasAndCase`、`FormatDetection.NamesWithoutAnAliasOrWithAnEmptyStemAreNotArchives`、`FormatDetection.EveryWritableFormatsExtensionRoundTrips`、`FormatDetection.ParseWritableFormatAcceptsWritableAliasesInAnyCaseExceptZstd`、`RoundTrip.SingleFileFormatsKeepTheStemAndBytesForEveryAliasSpelling` |
| `c0909c3`、PR #3：Explorer 以寬字元傳入含空白、括號、中文的參數 | 外殼交給 `archiver` 的每個參數，原樣（逐位元組）成為動作的檔案路徑，包括以 `-` 開頭、含 `&`、含非 ASCII 的名稱，以及看起來像選項的參數 | `ArgumentParsing.EveryActionKeepsEveryArgumentVerbatim`、`ArgumentParsing.DoubleDashMakesEverythingAfterItAPath` |
| `c0909c3`、PR #3；`c78e4c8`、PR #6：Explorer 命令與 CLI 的引號 | 對任何執行檔路徑（空白、括號、`&`、中文、UNC），產生的 `.reg` 文字可解析回命令，命令列依 Windows 規則切開後第一個引數就是該路徑、最後一個是 `%1`；圖示一律是加引號的路徑加資源索引；除路徑外，登錄內容與路徑無關 | `ExplorerRegistration.CommandsRoundTripThroughRegAndCommandLineQuoting` |
| `c78e4c8`、PR #6：WinRAR、7-Zip 切換參數 | 切換參數轉換重複套用結果不變；選項值不會被當成選項重新詮釋；`--` 之後的引數不被改寫；`-mx`、`-mx=` 加任意數字一律變成 `-l` 加同一個數字，非數字一律被拒絕 | `ArgumentParsing.SwitchNormalisationKeepsOptionValuesAndOperandsAfterTerminatorVerbatim`、`ArgumentParsing.SwitchNormalisationIsIdempotentAcrossTheTerminator`、`ArgumentParsing.PlainArgumentsPassThroughAndLevelSwitchesMapToLevels` |
| `ebe57ce`、PR #7：小尺寸圖稿須符合宣告尺寸 | PNG 槽只在檔頭為 PNG、寬等於高且在 1 到 512 之間時被接受；宣告為 S 像素的變體，只在實際邊長恰為 S 時被讀入；匯出遇到不符的變體必定拒絕，否則重新讀入後與原包完全相同，並可與一般 PNG、SVG 槽混用 | `IconPack.PngHeaderIsAcceptedExactlyWhenSquareAndWithinBounds`、`IconPack.VariantsAreAcceptedExactlyWhenActualSizeEqualsDeclaredSize` |
| `ebe57ce`、PR #7：雜湊標籤 `CRC / SHA` | 對任何執行檔路徑，產生的選單都含 `CRC / SHA` 標籤和對應的子命令 | `ExplorerRegistration.CommandsRoundTripThroughRegAndCommandLineQuoting` |
| 此次盤點：平行 CTest 暫存目錄爭用 | 多執行緒同時取得工作區時，不會拿到同一個目錄，每個目錄取得時是空的，釋放後不留任何東西（CLI 測試的輔助函式在另一個目標，這裡驗證本檔使用的同一規則） | `Workspaces.ConcurrentAllocationsAreExclusiveAndCleanedUp` |
| 未提交：ZIP 結尾目錄記錄搜尋（只讀最後 22 + 65535 位元組） | 註解長度 0 到 65535（更長者截為 65535）、前置任意位元組（偏移已調整，如自解壓縮外殼）、註解內含 EOCD 和本機標頭簽章，列出、註解、測試筆數、解壓縮位元組都與沒有這些時相同；註解在新增、刪除、重新命名後不變 | `Zip.CommentLengthAndPrefixedDataNeverChangeWhatIsListed`、`Zip.AddRemoveRenameAndCommentAgreeWithAModelAfterEveryStep` |
| 未提交：ZIP 偏移加大小溢位 | 只要儲存的偏移加長度（32 位元欄位，或 ZIP64 額外欄位的 64 位元值）在 64 位元運算下超出檔案，`list` 或 `test` 必定以格式錯誤失敗；任何欄位變異只會成功或丟出 `ArchiverError`，不會丟出其他例外 | `Zip.MutatedHeaderFieldsFailCleanlyAndNeverWrapAround` |
| 未提交：TAR 預覽長度在 `SIZE_MAX` | 對所有可讀格式、任何內容長度 L 與上限 M（0、1、L-1、L、L+1、64 KiB 邊界、`SIZE_MAX-1`、`SIZE_MAX`），預覽恰為前 min(L, M) 位元組，且 `truncated` 恰在 L 大於 M 時為真 | `Preview.ReturnsExactlyTheBoundedPrefixAndFlagsTruncationExactly`、`Tar.LongNamesAndEdgeMtimesSurviveTheHeaderEncoding` |
| 未提交：資料夾樹查詢 | 樹恰含各項目的祖先資料夾，每個一次、父在子之前、同層排序，且與輸入順序無關；深度至 250、同層至 2500 項 | `FolderTree.ContainsExactlyTheAncestorFoldersEachOnceParentsFirst`、`FolderTree.IsIndependentOfInputOrder` |
| 未提交：結尾目錄與預覽改寫不得改變封存內容 | 每種可建立的格式，含空白、括號、`&`、中文、前導 `-`、100 字元以上的名稱、空檔、空資料夾，建立、列出、測試、解壓縮後名稱和位元組不變，`list` 的名稱、大小、CRC-32 與建立的檔案一致；TAR 名稱到 700 位元組、各種 mtime 都能完整往返 | `RoundTrip.MultiEntryFormatsReturnTheSameNamesAndBytes`、`RoundTrip.SingleFileFormatsKeepTheStemAndBytesForEveryAliasSpelling`、`Tar.LongNamesAndEdgeMtimesSurviveTheHeaderEncoding` |

### 以屬性測試找到的問題

下列屬性最初在程式碼上失敗，當時以 `DISABLED_` 前綴保留。對應的缺陷修正後，五項都已啟用並通過。

| 屬性測試 | 最小重現輸入（修正前） | 修正 |
| --- | --- | --- |
| `RoundTrip.AdvertisedFormatsCanBeCreated` | `can_create(Format::SevenZ)`、`can_create(Format::Xz)`、`can_create(Format::TarXz)` 為真，但 `create()` 丟出 unsupported | `can_create` 只對內建編碼器的格式為真 |
| `ArgumentParsing.DoubleDashMakesEverythingAfterItAPath` | `archiver -- -(parens)` 丟出 `unknown option: --` | GUI 與 `rarc` 的所有命令都接受 `--` |
| `ArgumentParsing.SwitchNormalisationIsIdempotentAcrossTheTerminator` | `normalize_switches({"--", "-m3"})` 得到 `{"-m3"}`，再轉換一次得到 `{"-l", "3"}` | 輸出不保留 `--`，邊界記在 `positional_from`。屬性改為：把 `--` 放回邊界後再轉換，結果不變。結尾懸空的取值選項（例如單獨的 `-p`）不在此屬性範圍 |
| `FormatDetection.ParseWritableFormatAcceptsZstdSpellings` | `parse_writable_format("zstd")` 與 `("tar.zstd")` 回傳空值 | 命令列格式名稱接受 `zstd`、`tar.zstd` |
| `Zip.PrependedDataWithoutAdjustedOffsetsIsStillReadable` | 任何 ZIP 前面多寫一個位元組，`list` 丟出 `corrupt ZIP central directory header` | 讀取時由中央目錄結尾與結尾記錄的間隔推算前置資料長度 |

### 沒有轉成屬性測試的缺陷

| 來源 | 原因 |
| --- | --- |
| `48297cf`、PR #2 PowerShell 寫檔參數繫結 | 缺陷在 `packaging/windows/test-installer.ps1` 本身，只能在 Windows 安裝測試機執行，單元測試目標無法執行 |
| `c0909c3`、PR #3 `rarc` 版號寫死 | 需要實際建置的 `rarc` 執行檔與 CMake 版號，屬於整合測試目標 |
| `c0909c3`、`1d1ee18`、PR #3 Explorer 登錄的註冊、舊版選單清理、解除註冊失敗重試 | 需要真實的 HKCU 登錄、權限控制代碼和舊版安裝程式；單元測試只能驗證產生的 `.reg` 文字（已轉成上表的屬性） |
| `20e13fa`、PR #5 GUI 與 CLI 的 PE 子系統 | 屬於建置產物的屬性，需要已連結的 `archiver.exe` 和 `rarc.exe`，由整合測試目標檢查 |
| `c78e4c8`、PR #6 執行檔路徑含空格與 `&` 時的退出碼與標準輸出、錯誤通道 | 需要啟動實際的子行程，屬於整合測試目標 |
| `ebe57ce`、PR #7 舊獨立命令的完整命令所有權 | 資料在登錄中，需要安裝測試機 |
| `b93cc49`、PR #7 發行說明的壓縮、解壓縮選項 | 比對的是文件文字與實際 `rarc` 的行為，屬於整合測試目標；切換參數轉換本身的規則已轉成上表的屬性 |
| 此次盤點：CLI 測試因 JSON 欄位缺失而崩潰 | 缺陷在測試程式碼的輔助函式（`tests/integration/test_rarc_cli.cpp`），不在產品程式碼 |
