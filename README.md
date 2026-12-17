# ImgSpec

静止画像ファイル（png / jpeg / tif / tga / sgi など）の情報を読み取り、
サイズ・カラータイプ・ビット深度・チャンネル数・圧縮方式・dpi などを
JSON で返すコンソールアプリです。
動画用ツール [MovSpec](https://github.com/bryful/MovSpec) の姉妹ツールです。

## 使い方

```
imgspec photo.jpg
imgspec a.png b.tif c.tga d.sgi
imgspec "*.png"
imgspec -r D:\Pictures
imgspec --compact photo.jpg > info.json
```

複数ファイル、ワイルドカード（アプリ側で展開）、フォルダ指定に対応しています。

### オプション

| オプション | 説明 |
| --- | --- |
| `-r`, `--recursive` | フォルダを再帰的に検索 |
| `--compact` | 圧縮JSON（デフォルトは整形JSON） |
| `--pretty` | 整形JSON |
| `-o`, `--output <file>` | JSONをファイルに出力 |
| `--stdin` | 標準入力からファイルパスを1行ずつ読む |
| `--ffprobe <path>` | フォールバックに使う ffprobe のパスを指定 |
| `--no-ffprobe` | 内蔵パーサーのみ使用 |
| `-h`, `--help` | ヘルプ |
| `--version` | バージョン表示 |

終了コード: `0` = 全ファイル成功、`1` = 一部失敗（失敗分は `error` 付きで
JSONに出力）、`2` = 使い方エラー。

## 出力例

```json
[
  {
    "file": "photo.jpg",
    "fileName": "photo.jpg",
    "format": "jpeg",
    "formatName": "JPEG",
    "sizeBytes": 4862,
    "width": 800,
    "height": 600,
    "displayWidth": 600,
    "displayHeight": 800,
    "bitDepth": 8,
    "bitsPerPixel": 24,
    "channels": 3,
    "colorType": "RGB",
    "hasAlpha": false,
    "compression": "jpeg",
    "dpiX": 72,
    "dpiY": 72,
    "orientation": 6,
    "frames": null,
    "source": "builtin",
    "details": {
      "jfifVersion": "1.1",
      "hasExif": true,
      "progressive": true,
      "sofMarker": 194,
      "samplingFactors": "2x2,1x1,1x1"
    }
  }
]
```

- `width` / `height` は格納されているピクセルサイズです。EXIF orientation が
  5〜8（90度回転）の場合は、表示サイズを `displayWidth` / `displayHeight`
  として追加します。
- `bitDepth` は1チャンネルあたりのビット数、`bitsPerPixel` はピクセル全体の
  ビット数です。
- `frames` はアニメーション（GIF / WebP / APNG）のフレーム数や、マルチページ
  TIFF / ICO の枚数です。単一画像では `null` になります。
- 取得できない値は `null` になります。
- `details` には形式ごとの追加情報（パレット数、インターレース、ICCプロファイル、
  ソフトウェア名、タイルサイズ、チャンネル名など）が入ります。
- `source` は取得方法（`builtin` / `ffprobe`）を示します。

## 対応形式

内蔵パーサーで直接解析します（外部ツール不要）。

- PNG / APNG（カラータイプ、ビット深度、パレット、pHYs の dpi、gamma、ICC、EXIF orientation、アニメーション）
- JPEG（プログレッシブ、サンプリング係数、JFIF dpi、EXIF orientation、CMYK/YCCK）
- JPEG 2000（JP2 / J2K）
- TIFF / BigTIFF（圧縮方式、Photometric、dpi、マルチページ、タイル、機種・ソフトウェア名。DNG / CR2 / NEF も一部対応）
- TGA（カラーマップ / グレースケール / RLE、原点、アルファビット）
- SGI RGB（RLE、8/16bit、チャンネル数、イメージ名）
- BMP（DIBヘッダー、圧縮、dpi）、ICO / CUR（複数サイズ）
- GIF（アニメーションフレーム数、ループ、透過、インターレース）
- WebP（VP8 / VP8L / VP8X、アニメーション、アルファ、EXIF）
- PSD / PSB（カラーモード、チャンネル数、圧縮）
- AVIF / HEIC / HEIF（ispe サイズ、pixi ビット深度、回転）
- OpenEXR（チャンネル名、圧縮、dataWindow / displayWindow）
- Radiance HDR、QOI、DDS（DXT等）、PNM（PBM/PGM/PPM/PAM）、PCX、XBM / XPM、SVG

内蔵パーサーで判別できない形式は、ffprobe（FFmpeg）が見つかれば
フォールバックとして使います。探索順は `--ffprobe` 指定 →
exe と同じフォルダ → PATH です。

## ビルド

C++17 単一ファイル（`src/imgspec.cpp`）で、外部ライブラリは不要です。
C++20 でもそのままビルドできます。

### Visual Studio 2026

`ImgSpec.sln` を開いて `Release | x64` でビルドしてください。
`bin\x64\Release\ImgSpec.exe` が生成されます。
（ツールセットは `$(DefaultPlatformToolset)` なので Visual Studio 2022 でも開けます。
Release は /MT 静的リンクで、VC++ランタイムの再配布は不要です。）

### コマンドライン

```bat
build.bat
```

```powershell
.\build.ps1
```

vswhere で Visual Studio を自動検出してビルドします。
MinGW の場合は `-municode` が必須です（`build.ps1` は自動で付けます）。

Linux / macOS では `./build.sh` でビルドできます。

## 同梱exeについて

zip に含まれる `ImgSpec.exe` は Windows 10/11 x64 向けのビルド済みバイナリです。
追加DLLは不要です（UCRT と KERNEL32 のみ使用）。
