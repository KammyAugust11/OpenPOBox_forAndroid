# OpenPoBoxAndroid — OpenPOBox の Android 移植試作

OpenPOBox 1.2.5（増井俊之氏の予測入力システム POBox のオープン実装）を
Android の IME として動かすための試作プロジェクト。
**コードレベルの雛形であり、APK ビルドは未実施**（この開発 VM には
Android ツールチェーンが無いため。ビルドは Android Studio のある PC で行う）。

> ライセンス: 本リポジトリは **GPL-2.0** で公開する（詳細は末尾の
> 「出典・ライセンス」節と `LICENSE` ファイルを参照）。

## アーキテクチャ

```
[Keyboard UI]  PoBoxImeService (InputMethodService, Kotlin)
      |  romaji composing buffer / candidate strip / commit
      v
[Facade]       PoBoxEngine (Kotlin object)
      |  charset handling: EUC-JP / Shift_JIS <-> UTF-8 (java.nio.charset)
      |  JNI は byte 配列で受け渡し (cpp/pobox_jni.c)
      v
[Engine]       libpobox.so
                 poboxlib.c  - POBox API (pobox_search / getcands / select / regword)
                 asearch.c   - 曖昧検索ライブラリ
                 romakana_he.c - ローマ字→かなテーブル (生成済み)
      |
      v
[Dictionary]   learndic (アプリ内蔵ストレージ, POBox テキスト形式)
```

- デスクトップ版 pbserver は TCP ソケット（port 1178、SKK skkserv 拡張
  プロトコル）でクライアントと話すが、Android では **ソケットを使わず
  エンジンをライブラリとして直接呼ぶ**。`pbserver.c` / `server.c`
  （main とソケットループ）はビルド対象から除外してある。
- エンジンのデスクトップ実証結果（ビルド手順・プロトコル・候補の実例）は
  `~/workspace/openpobox-check/BUILD-NOTES.md` を参照。

## ファイル構成

```
settings.gradle.kts / build.gradle.kts / app/build.gradle.kts
app/src/main/AndroidManifest.xml          IME サービス宣言
app/src/main/res/xml/method.xml           IME subtype 定義
app/src/main/java/net/pitecan/poboxime/
    PoBoxImeService.kt                    IME 本体 (POBox Touch 風 UI + フリック数字入力)
    PoBoxEngine.kt                        JNI ファサード + 符号化変換
app/src/main/cpp/
    CMakeLists.txt
    pobox_jni.c                           JNI ブリッジ
    engine/                               OpenPOBox からコピーした C ソース
        poboxlib.c / poboxlib.h / asearch.c / asearch.h
        romakana_he.c / romakana.h / lookup.c / lookup.h / gc.h
app/src/main/assets/README.txt            learndic 配置方法
tools/convert_dict_utf8.py                辞書 EUC/SJIS -> UTF-8 変換
```

## ビルド方法（未検証・PC 側作業）

1. Android Studio でこのフォルダを開く（AGP 8.5.2 / Kotlin 2.0.20 想定）。
2. `assets/learndic` に辞書シードを置く（assets/README.txt 参照）。
3. `:app:assembleDebug` で APK を生成し、端末の設定から IME を有効化する。

## POBox Touch 風 UI（操作系）

操作の主役はキーボードではなく候補バー、という POBox Touch の考え方を
IME の UI 層（PoBoxImeService.kt）に実装した。

### 候補バー
- **常時表示・固定高**: 入力ビューの最上部に高さ固定（56dp）の候補
  ストリップを常設する。候補の有無でキーボードがリサイズされない。
  左端に現在の読み（ローマ字パタン）を表示し、右側が候補エリア。
- **1打鍵ごとに更新**: 打鍵・削除のたびにエンジン検索を prefix/
  曖昧モード（searchmode 0）で再実行し、候補をインクリメンタルに
  差し替える。検索のたびにストリップは左端へスクロールリセット。
- **曖昧検索前提**: 読みを最後まで入れなくても候補が出るのが前提。
  エンジン側の実測仕様として、`pobox_searchmode()` の approximate
  フラグは `(mode | POBOX_APPROXIMATE)` で計算されるため常時 ON
  （上流の癖。エンジン改変禁止のためそのまま活用する）。部分読み・
  子音だけのパタンでも候補バーが更新され続ける。
- **横スクロール＋タップ確定**: 候補はタッチ前提の大きさのチップで
  横並び、フリック/スワイプでスクロール。タップで即 commitText し
  次の入力へ移る。先頭候補は強調表示され、空白/確定キーの確定対象
  でもある（POBox の「先頭候補が現在の本命」の見せ方）。
- **学習の反映**: 候補を確定すると `PoBoxEngine.select(index)` を
  呼ぶ。エンジン側 `pobox_select()` が選択単語を（読みパタン付き＋
  コンテクスト付きで）learndic に `pobox_regword` 登録し、エントリを
  辞書の先頭へ移動させるため、次回同じ読みではその単語が候補の
  先頭に出る（poboxlib.c で確認済み。JNI 側の追加は不要だった）。
  注意: select の index はエンジンの現候補リストに対するものなので、
  次の検索より前に呼ぶこと（実装は確定直後に呼んでいる）。

### フリック数字入力（追加仕様）
- 最上段の文字キー **q w e r t y u i o p を上フリックで 1 2 3 4 5 6
  7 8 9 0** を入力する（対応はキー上の小さいヒント数字と、フリック
  中にキーの上へ出るプレビューポップアップで提示）。
- 実装は `FlickKeyButton`（Button 継承）: タッチ開始位置から上方向
  24dp を超えたらフリック成立とみなしプレビューを表示、離した時点
  で成立していればフリック側アクション、そうでなければタップ扱い。
- 数字は読みの一部ではなくリテラル文字として commitText する。
  変換中の読みがある状態でフリックした場合は、先に先頭候補で確定
  （POBox 流の確定）してから数字を入れる。
- フリック機構自体は汎用化してあり、他キーへのフリック割当も
  `flickKey(label, flickLabel, onTap, onFlick)` で追加できる。

### 実機で確認・調整すべき点（コード値はいずれも暫定）
- 候補バーの高さ 56dp / キー高 52dp が指の大きさに対して適正か。
- フリック閾値 24dp の感度（誤爆と取りこぼしのバランス）、
  プレビューポップアップの表示位置・大きさ（56dp）。
- 候補チップを毎打鍵で全件生成し直す方式の描画コスト（候補は最大
  100件）。実機で重ければチップの再利用/ページング化が必要。
- 候補チップ・プレビューの配色は仮置き（ライトテーマ前提）。
  ダークモード対応は未実施。
- ⌫ の長押しリピート削除は未実装（タップ単発のみ）。
- 記号入力・大文字（Shift）は未実装。数字はフリックで賄う設計。

## 残課題

1. **符号化の正規化（最重要）**: エンジンは UTF-8 以前の設計。
   パタンはローマ字 ASCII、エンジン生成のかな候補は EUC-JP、辞書
   （fugodic）由来の単語は Shift_JIS で、応答が混在する。現雛形では
   Kotlin 側で候補ごとに EUC-JP→SJIS の順に復号して吸収しているが、
   これは暫定策。恒久対応は「辞書を UTF-8 化（tools/ 変換済みを
   使えるよう）＋エンジン内部文字列の UTF-8 化」。
   - 検証済み事実: fugodic は EUC ではなく **Shift_JIS**（103,826 行中
     1 行だけ元データ破損あり）。
2. **辞書の現代化**: fugodic は 2001 年時点の語彙。本筋は現代 SKK 辞書
   （SKK-JISYO 等）から `dict/tools/skkdic2kanadic` で POBox 形式へ
   再生成すること。新語は大半がカタカナ・固有名詞なので、生成時に
   取り込む方針で足りる。
3. **glib**: デフォルト構成では **不要**（デスクトップ実証でリンクは
   libc のみと確認）。`--enable-sary` 相当（Sary 静的辞書）を使う場合
   のみ glib/libsary の扱いが課題になる。CMake でも USESARY /
   USELOOKUP / USEGC は有効化していない。
4. **JNI ブリッジの検証**: この VM には JDK/NDK が無く、pobox_jni.c は
   コンパイル未検証（エンジン部の C ソースはホスト gcc で構文チェック
   済み）。PC 側初回ビルドで JNI 署名・文字コード境界を要確認。
5. **IME 機能の不足**: 候補バー/フリック数字入力は実装済み（上記
   「POBox Touch 風 UI」参照）。残りは候補のページングなし（横
   スクロールで代替）、⌫ 長押しリピートなし、記号・Shift なし、
   文節変換なし（POBox は予測候補方式で、かな漢字変換エンジンでは
   ない点に注意。デスクトップ版も変換は辞書候補＋学習が本体）。
6. **ライセンス**: 解決済み。下記「出典・ライセンス」節のとおり
   GPL-2.0 で公開する（`LICENSE` ファイル同梱）。

## 出典・ライセンス

- 本プロジェクトは、増井俊之氏（Sony CSL）が開発した予測入力システム
  **POBox** のオープン実装 **OpenPOBox 1.2.5** を原典とする、Android
  への移植試作である。エンジン部（`app/src/main/cpp/engine/`）は
  OpenPOBox 1.2.5 の C ソースをコピーし、最小限の移植作業を行ったもの。
- 原典のライセンスについて: OpenPOBox 1.2.5 の配布 tarball 自体には
  ライセンス文面が含まれていない。一方、OpenEmbedded の meta-opie
  レシピ（`poboxserver_1.2.5.bb`）のメタデータには `LICENSE = "GPL"`
  と明記されている。本プロジェクトではこのメタデータに基づき、原典は
  GPL でライセンスされているものと判断した。
- 同梱辞書（`app/src/main/assets/fugodic-utf8.txt`）は OpenPOBox の
  fugodic であり、その語彙は **SKK 辞書** 由来である。SKK 辞書も
  GPL でライセンスされている。
- 採用する版について: 原典は 2001 年の配布物であり、レシピの表記は
  "GPL" のみで版の指定がない。時代的に標準であった **GPL version 2**
  を採用する（v2-only の可能性を排除できないため v3 にはしない）。
- 以上により、本リポジトリ全体を **GNU General Public License
  version 2（GPL-2.0）** で公開する。ライセンス全文は `LICENSE`
  ファイルを参照。
