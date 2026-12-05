<p align="center">
  <img src="src/data/images/product_icon_32bpp-128.png" alt="Jasmine アイコン" width="96" />
</p>

<h1 align="center">Jasmine Windows</h1>

<p align="center">
  高速・高精度な変換エンジンを搭載した Windows 向け日本語入力（IME）
</p>

<p align="center">
  <a href="https://github.com/pakutoma/jasmine-windows/actions/workflows/windows_jasmine.yml">
    <img src="https://github.com/pakutoma/jasmine-windows/actions/workflows/windows_jasmine.yml/badge.svg" alt="Build Windows x64 MSI" />
  </a>
</p>

<p align="center">
  <a href="https://github.com/pakutoma/jasmine-windows/releases">GitHub Releases</a>
  ·
  <a href="https://huggingface.co/pakutoma/jasmine-conversion">変換モデル (Hugging Face)</a>
</p>

---

## Jasmine Windows について

**Jasmine Windows** は、[Mozc](https://github.com/google/mozc) をベースに、高速・高精度な独自のかな漢字変換エンジン **Jasmine 変換** と拡張辞書を搭載した Windows 向け日本語入力（IME）です。

### 高速・高精度な変換エンジン Jasmine 変換を搭載
- Jasmine 変換は、ニューラル変換並みの変換精度と軽快な変換速度を両立する新しい変換エンジンです。
- PC の空き容量に合わせて、変換モデル（軽量版 1 GB／標準版 5 GB／大容量版 10 GB）を選択できます。

### 入力を外部に送信しないオフライン設計
- 変換処理はすべて PC 内で完結します。入力内容は決して外部サーバーへ送信されません。
- インターネット接続は変換モデルのダウンロードにのみ使用します。

---

## Jasmine 変換について

Jasmine 変換は、Mozc・大規模な事前計算テーブル・軽量な機械学習を組み合わせたハイブリッド変換エンジンです。

事前計算テーブルと機械学習モデルを格納した変換モデルは Hugging Face で公開しています。

- **配布リポジトリ**: [pakutoma/jasmine-conversion (Hugging Face)](https://huggingface.co/pakutoma/jasmine-conversion)
- **学習・圧縮・ベンチマーク実装**: [pakutoma/jasmine-tools (GitHub)](https://github.com/pakutoma/jasmine-tools)

| 種類 | サイズ | 特徴 |
| :--- | :---: | :--- |
| **軽量版** | 1 GB | ストレージ容量を抑えつつ Jasmine 変換を利用できる構成 |
| **標準版** | 5 GB | 変換精度と容量のバランスを取った構成 |
| **大容量版** | 10 GB | 最も大規模な事前計算テーブルを搭載した構成 |

---

## ベンチマーク

### 変換精度

外部公開ベンチマーク 2 種（[`AJIMEE-Bench`](https://github.com/azooKey/AJIMEE-Bench) 200 問および [Anthy `corpus.1`](https://github.com/netsphere-labs/anthy/blob/master/corpus/corpus.1.txt) 1,745 問）での変換精度比較です。

| モデル | `AJIMEE-Bench` (`200`)<br>Acc@1 / CER | `Anthy corpus.1` (`1,745`)<br>Acc@1 / CER |
| :--- | :---: | :---: |
| Mozc | 55.00% / 4.99% | 63.67% / 5.69% |
| ニューラル変換モデル `zenz-v3.2-small` | 85.00% / 1.77% | 69.74% / 4.52% |
| **Jasmine 変換 軽量版** | **84.50%** / **1.60%** | **70.43%** / **4.35%** |
| **Jasmine 変換 標準版** | **88.50%** / **1.23%** | **71.06%** / **4.23%** |
| **Jasmine 変換 大容量版** | **88.50%** / **1.18%** | **70.43%** / **4.33%** |

詳細な評価条件・文脈別の内訳・比較対象および再現手順は [pakutoma/jasmine-tools](https://github.com/pakutoma/jasmine-tools) を参照してください。

---

## 使い方・ビルド

### 動作環境
- **OS**: Windows 10（バージョン 1809 / ビルド 17763）以降
- **アーキテクチャ**: x64（ARM64 版 Windows は現在対象外です）
- **ストレージ空き容量**: 選択する変換モデルに応じて約 1 GB〜10 GB 程度（変換モデルなしでも拡張辞書付き Mozc として動作します）

### 初回セットアップ
1. [GitHub Releases](https://github.com/pakutoma/jasmine-windows/releases) から最新の `JasmineWindows64.msi` をダウンロードして実行します（管理者権限が必要です）。`C:\Program Files (x86)\Jasmine` にインストールされ、既存の Mozc / Google 日本語入力とは別に IME **Jasmine** が登録されます。
2. インストール完了後、**「Jasmine 変換データ セットアップ」** ダイアログが自動的に起動します。PC の空き容量に合わせて変換モデル（軽量版 1 GB／標準版 5 GB／大容量版 10 GB）を選択し、**「ダウンロードして適用」** をクリックします（SHA-256 検証および中断後のレジュームに対応しています）。
3. `Win + Space`（またはタスクバー右下の入力インジケーター）から **Jasmine** を選択すると、IME を切り替えて利用を開始できます。
4. **常に Jasmine を使う場合（既定の IME の変更）**: `Win + Space` での切り替えは再サインイン時などに元の IME へ戻ることがあるため、Windows の設定から既定の入力方式を変更してください。
   - **Windows 11**: **設定** → **時刻と言語** → **入力** → **キーボードの詳細設定** → **「既定の入力方式の上書き」** で **「日本語 - Jasmine」** を選択
   - **Windows 10**: **設定** → **デバイス** → **入力** → **キーボードの詳細設定** → **「既定の入力方式の上書き」** で **「日本語 - Jasmine」** を選択

変換モデルは、あとから以下のいずれかでも導入・切り替え・削除できます。

- タスクバーの IME アイコン右クリックメニュー → **「変換データの管理...」**
- プロパティ画面（一般タブ）→ **「変換データの管理...」**
- コマンドライン: `"C:\Program Files (x86)\Jasmine\jasmine_tool.exe" --mode=jasmine_data_dialog`

### ソースからのビルド

- **必要環境**:
  - Windows 10 / 11 (x64)
  - Visual Studio 2022（C++ によるデスクトップ開発 / MSVC）
  - Python 3
  - [Bazelisk](https://github.com/bazelbuild/bazelisk)
  - .NET 8 Runtime（MSI ビルド時の WiX 5.0.2 実行に必要。SDK は不要です）

1. 依存関係と Qt 6 の準備:
   ```powershell
   cd src
   python build_tools/update_deps.py
   python build_tools/build_qt.py --release --confirm_license
   cd ..
   ```

2. MSI インストーラーのビルド（`dist\JasmineWindows64.msi` が生成されます）:
   ```powershell
   .\tools\jasmine\build_msi.ps1
   ```

3. 開発用のサイドバイサイドビルド・インストール（任意・MSI を経由せずにローカルへ配置する場合）:
   ```powershell
   # バイナリのビルドと dist\Jasmine へのステージング
   .\tools\jasmine\build_win_release.ps1

   # 管理者権限の PowerShell でインストール（変換データ設定は別に行う場合）
   .\tools\jasmine\install_side_by_side.ps1 -SkipDataSetup

   # アンインストール（管理者権限の PowerShell）
   .\tools\jasmine\uninstall_side_by_side.ps1
   ```

Windows 向け前提ツール（Visual Studio / Python / Bazelisk 等）の環境構築については upstream Mozc の [docs/build_mozc_in_windows.md](docs/build_mozc_in_windows.md) も参照してください（MSI のビルドには `bazelisk build package` ではなく必ず上記の `.\tools\jasmine\build_msi.ps1` を使用してください）。

### バージョニング

Jasmine Windows は [src/version.bzl](src/version.bzl) に基づくセマンティックバージョニング（`MAJOR.MINOR.PATCH`）と Git 短縮コミットハッシュを採用しています。現在のバージョンは「Jasmine について」ダイアログまたはプロパティ画面から確認できます。

---

## ライセンス

[BSD 3-Clause License](LICENSE)（Copyright 2026 pakutoma / Based on Mozc, Copyright 2010-2026 Google LLC）

拡張辞書・変換データ・Qt 6 ランタイム（LGPL v3）等の帰属表示およびライセンス全文は [NOTICE.jasmine](NOTICE.jasmine) および [src/data/installer/credits_en.html](src/data/installer/credits_en.html) に収録しています。

## オープンソースライセンス・謝辞

Jasmine Windows は [Mozc](https://github.com/google/mozc)（Copyright 2010-2026 Google LLC, BSD 3-Clause License）を元に作成しました。また、以下のソフトウェアおよび言語資源を利用しています。

### 変換基盤
- **[Mozc](https://github.com/google/mozc)** — BSD 3-Clause License

### 辞書および変換モデル
- **[SudachiDict](https://github.com/WorksApplications/SudachiDict)** — Apache License 2.0（The UniDic Consortium 由来データを含む, BSD-3-Clause）
- **[mecab-ipadic-neologd](https://github.com/neologd/mecab-ipadic-neologd)** — Apache License 2.0（はてなキーワード等の外部言語資源を含む）
- **[FineWeb-2](https://huggingface.co/datasets/HuggingFaceFW/fineweb-2)** — [ODC-By 1.0](https://opendatacommons.org/licenses/by/1-0/)（Contains information from FineWeb-2, which is made available under the ODC-By v1.0 license.）

### サードパーティおよび Mozc 由来データ
- [src/third_party/](src/third_party): 各サブディレクトリ内の著作権・ライセンス表記を参照してください。
- [src/data/dictionary_oss/](src/data/dictionary_oss): 複数ライセンス混在。詳細は [src/data/dictionary_oss/README.txt](src/data/dictionary_oss/README.txt) を参照してください。
- [src/data/test/dictionary/](src/data/test/dictionary): `src/data/dictionary_oss/` と同様です。
- [src/data/test/stress_test/](src/data/test/stress_test): Public Domain。詳細は [src/data/test/stress_test/sentences.txt](src/data/test/stress_test/sentences.txt) のコメントを参照してください。
