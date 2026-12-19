# Privacy Policy

Pellic is a screenshot and screen-recording tool for Windows.

**Pellic collects no data.** It has no accounts, no analytics, no telemetry, no crash reports sent anywhere and no advertising, and it never makes a network connection (no update checks either). Nothing you capture or record leaves your PC unless you copy, drag or share it yourself.

## What is stored, and where

Everything stays on your PC, in your own user profile:

| Data | Location |
| --- | --- |
| Screenshots | `Pictures\Pellic` |
| Screen recordings (MP4 / GIF) | `Videos\Pellic` |
| Incomplete recording and local session receipt | `Videos\Pellic\.pending` |
| Settings (shortcuts, options) | `%LOCALAPPDATA%\Pellic\settings.ini` (next to `Pellic.exe` in portable mode) |
| Thumbnail cache | `%LOCALAPPDATA%\Pellic\thumbs` (next to `Pellic.exe` in portable mode) |
| Diagnostic log and crash dumps | `%LOCALAPPDATA%\Pellic\logs` (next to `Pellic.exe` in portable mode) |

The diagnostic log records events such as start, exit and errors (with error codes and at most a file name); it never contains what you captured, window titles or your folder names, and is capped at about 2 MB. When Pellic crashes it writes a crash dump (a snapshot of its own memory at that moment, which may include parts of what was on screen) to the same folder and keeps only the latest five. Neither is ever sent: they are there so you can attach them to a bug report yourself if you choose ("Open logs folder" in the tray menu opens the folder).

Pellic copies each screenshot to the Windows clipboard. When the file is saved, Pellic also puts its full path on the clipboard so you can paste the file into File Explorer. Deleting these folders removes everything Pellic has stored. Uninstalling Pellic never deletes your captures.

While recording, media is written under `.pending` with a small receipt containing its intended file name. It becomes a gallery item only after finalization and native worker cleanup succeed. Interrupted, timed-out or failed recordings stay there for manual recovery or deletion; they are not uploaded, automatically published, or silently deleted. They may contain captured video and audio.

## Microphone

Pellic uses the microphone only while the microphone option is on in the recording bar. Before a recording starts, Pellic reads the microphone's input level only to draw the level gauge on the bar; that level is not saved or sent. During a recording, the microphone audio is written into the recording file on your PC and is not sent anywhere. System-audio capture records the sound your PC plays, again only into the recording, and only when enabled.

## Contact

Questions about this policy: open an issue in the Pellic GitHub repository.

---

# プライバシーポリシー（日本語）

Pellic はデータを一切収集しません。アカウント、解析、テレメトリ、クラッシュレポートの送信、広告はなく、ネットワーク接続も行いません（更新確認もありません）。撮影した画像や録画は、ユーザー自身がコピー・共有しない限り PC の外に出ません。

保存先はすべて自分の PC のユーザープロファイル内です。スクリーンショットは `Pictures\Pellic`、録画は `Videos\Pellic`、設定とサムネイルキャッシュは `%LOCALAPPDATA%\Pellic`（ポータブル版では `Pellic.exe` と同じフォルダー）です。撮影した画像は Windows のクリップボードにもコピーされます。保存に成功すると、エクスプローラーに貼り付けられるように、ファイルのフルパスもクリップボードに追加されます。

録画中は `Videos\Pellic\.pending` に動画・音声と予定ファイル名を含む小さなreceiptを保存し、最終化と native worker の後片付けに成功してからギャラリーへ公開します。失敗・時間超過・中断で残ったファイルは、手動で救済・削除できるよう保持します。自動公開・無断削除・送信はしません。

不具合の調査用に、動作ログとクラッシュダンプを `%LOCALAPPDATA%\Pellic\logs`（ポータブル版では `Pellic.exe` と同じフォルダーの `data\logs`）に保存します。ログには起動・終了・エラーなどの出来事とエラー番号（ファイル名まで）だけを書き、撮影内容、ウインドウのタイトル、フォルダー名は書きません。合計は約 2 MB までです。クラッシュダンプは Pellic が落ちたときのメモリの写しで、そのとき画面に出ていた内容の一部を含むことがあります。最新の 5 個だけを残します。どちらも送信されることはなく、不具合を報告するときにユーザーが自分で添付するためのものです（トレイメニューの「ログフォルダを開く」で開けます）。

マイクは、録画バーでマイクの録音をオンにしている間だけ使われます。録画を始める前は、入力レベルを操作バーのゲージに表示するためだけに読み取ります。その値は保存も送信もしません。録画の間は、マイクの音声が PC 上の録画ファイルに書き込まれるだけで、送信されません。

お問い合わせは Pellic の GitHub リポジトリの issue からお願いします。
