# 参照の実装の値と限界（implementation limits）

[English](implementation-limits.md)

状態: **この実装の文書**（OEP の仕様ではない）。OEP の仕様（oep-spec）が probe に選び方を任せた値と、この実装（OpenEmbeddedProbe の
ライブラリと `examples/Firmware/OepProbe`）が platform ごとに持つ限界を、1 か所にまとめる。仕様の規範はこの文書に依らない: 別の probe は
別の値を選んでよく、host はここの値に頼らない（仕様の待ちと宣言だけに頼る）。

TCP と Wi-Fi（port、mDNS、Wi-Fi の設定、測った値）は §6。

## 1. どの platform にも共通

### 1.1 宣言する値

| 値 | この実装 | 仕様 |
|---|---|---|
| max_op_ms（fn 0 の describe） | 10000 ms | 1〜600000 ms、値は probe が決める（core §7.5） |
| restart_max_ms（`oep.probe.restart`） | ESP32-P4 / ESP32-S3 3000 ms、classic ESP32 15000 ms（Wi-Fi の build、§6.1。Wi-Fi を外した build（`kWifi`）で 1500 ms）、RP2040 / RP2350 2000 ms、CH32 2000 ms | probe が決める（oep-if-restart §1） |
| lease の既定（open の lease_ms 0） | 3000 ms | 1000〜60000 ms（core §6.4） |
| 送り直しの表 | 8 件、1 件の応答は 1029 byte まで（それより大きい応答の送り直しは result_lost） | max_inflight 件以上（core §5.1） |
| コンソールの送りの列 | ストリームごとに 256 byte | 大きさは probe が決める（oep-if-console §2） |
| model、chip | ビルドの対象のチップの名前をハイフンなしの小文字で（`esp32p4`、`esp32p4x`、`esp32`、`esp32s3`、`rp2040`、`rp2350`、`ch32x035`、`ch32v307`、`ch32h417`）、動いている部品の型番とリビジョン（例 `esp32p4 v1.3`） | 任意の自由な文字列（core §7.5） |
| unit_id | チップの固有の番号を小文字の 16 進で | core §7.5 |

### 1.2 線の時間と回数

仕様（oep-if-debug §1〜§4）は、attach、scan、riscv-dm の reset を max_op_ms のうちに答えることだけを求め、host はその
引数の時間を max_op_ms として待つ。この実装の実際の値:

| 値 | この実装 | 意味 |
|---|---|---|
| 1 つの要求の中の線の再試行 | 200 ms | 遅い速さでの再試行を含む。使い切れば status line。それだけでは線切れにしない |
| 線切れ | 実時間で 1000 ms | 線からの応答の無い失敗が続き、その間に成功が無い。リセットの線を保つ間と、それを解いてからの 1000 ms は数えない |
| attach の予算 | 1000 ms | 速さの探索と再試行。reset TLV の hold_ms と、下の DM の待ちは含まない |
| scan の予算 | 500 ms | 要求が届いてからこれより後に組を始めない（少なくとも 1 組は試す）。1 組は attach の予算で抑える |
| scan の 1 回の組 | 多くても 255 | tried は u8 |
| リセットの線を離した後の DM の待ち | 700 ms | DMSTATUS を最も遅い速さで読み直す。attach の reset TLV と riscv-dm の reset の op。線の再試行に数えない |
| 高水準の op の中の DM の待ち | 1 つの待ちにつき 100 ms | abstractcs.busy、allhalted、allresumeack |
| reset の op の hart の待ち | 1 回の手順につき 100 ms、手順のやり直しは 1 回まで | |
| DMI の busy | 100 回まで再試行、その後 status wait | |
| SWD の WAIT | 100 回まで再試行、その後 status wait | |
| arm-adi の TAR の書き直し | 1 KiB の境界ごと | ADI が自動の増加を保証する範囲 |
| read_block / write_block の max_length | max_frame − 24 以下 | 要求と応答が max_frame に収まる |
| コンソールの DMSTATUS | その connection の riscv-dm の要求（と線の attach）に答えた後、次の DATA0 の読みの前。ほかに 20 ms ごと | 仕様（console §3）が求めるのは前者だけ。20 ms ごとの読みは、止まった hart が走り出したことと target の自分の再起動（havereset）を見るためのこの実装の間隔 |

この実装の attach の応答の待ちの上限は、1000 ms + hold_ms + 700 ms（max_op_ms の 10000 ms より短い）。値はライブラリの
`src/OepLimits.h`（`oep::limits`）にまとめてある。

**target の状態を変えない再試行（仕様 oep-if-debug §2）**: connection がある間、線の立て直しは設定の組（RVSWD は DMI 0x7E / 0x7D、SWIO は
同じ組と、DMCONTROL が dmactive を 0 と読むときの dmactive）だけを送る。target そのものをリセットしうる RVSWD の wake のパターンは、
connection の上では attach（新しい connection の立ち上げと、答えない既存の connection の立て直し、reset TLV）と riscv-dm の reset の op の
中でだけ送る（`DmiPhy::holdWakes` / `DmiPhy::WakeScope`）。コンソールの読みの中の立て直しは wake を送らないので、wake でしか戻らない線は
線切れ（1000 ms）で閉じ、host の attach で戻る。SWD の line reset と dormant からの wake は target の状態を変えないので、この制限の外。

**書き込みを繰り返さない（仕様 oep-if-debug §2）**: DMI の書き込みは PHY が一度だけ送る（線の再試行は読み出しだけ）。host の dmi の手順は
やり直さず、失敗したら done をそれより前の手順の数にして答える。write_block の語の書き込み（target の記憶への store）は一度だけ。
SWD の書き込みの転送をやり直すのは、ACK が無かったとき（target は書き込みを受けていない）と WAIT のときだけ。高水準の op の中で、
線の落ちを見たまとまり（§1.4）をやり直すのは、probe が選んだ値をレジスタに置く設定（a0 / a1、program buffer、DATA1 の番地、dcsr、
run の host のレジスタと dpc、abstractauto と DATA0 / DATA1 の書き戻し）だけで、同じ値をもう一度置く。target の記憶への書き込みと、
一度で意味が変わる書き込み（resumereq、ndmreset）はやり直さない。

### 1.3 search_retries の数え方

attach の応答の search_retries（仕様では「診断用、数え方は実装が決める」）は、立ち上げ（wake / 設定の手順、速さを選ぶこと、それを
確かめること）の各段の最初の試しを超えて要った試しの数で、次のそれぞれを 1 と数える: やり直した確かめの読み出し 1 つ、または書き込みと
その読み返し 1 つ。やり直したパス（1 つの速さでの読み出しか書き込みの往復のまとまり）。選んだ速さで書き込みの確かめが失敗した後の、遅い
速さへの切り替え。立ち上げ全体のやり直し。wake のある線では、答えのあった wake より前の、答えの無かった wake。速い速さで失敗して速い速さの
探索を終わらせた読み出しは数えない。0xFFFF で止まる。立ち上げが行われた attach（新しい connection、reset TLV 付き、max_speed のために
速さを下げた既存の connection）でだけ送る。

### 1.4 dmi の要求ごとの線の確かめ

線によっては、hart の状態が変わった後に線が 0.7〜2 ms 落ち、その間、書き込みは消え、読み出しは前の値か全部 1 を返す（エラーにならない）。
この実装は、dmi の要求ごとに、手順の前と後に線を 1 度ずつ見る（DMSTATUS がモジュールのもので authenticated が立ち、DMCONTROL の bit 7 が
0: 落ちた線は全部 1 か前の値を両方に返すので両立しない）。間に PHY の立て直しが入っていないことも数で見る。確かめに通らない要求は、
値を返さずに status line で答え、done は確かめが失敗する前に済んだ手順の数（その中の書き込みは行われたかもしれない）。高水準の op
（block、run、step、reset）は手順をまとまりに分け、まとまりごとに線を確かめる（DMCONTROL の dmactive と hart 0 も見る）。仕様が求めるのは、
線の失敗を見つけた要求を success で返さないことと、書き込みを繰り返さないことだけ（oep-if-debug §2）。

### 1.5 DATA0 / DATA1 の書き戻し

コンソールの方式は DATA0 / DATA1 を target との郵便受けに使う。probe は、自分の高水準の op の抽象コマンドで使った DATA0 / DATA1 を
応答の前に戻す（仕様 oep-if-debug §4）: read_block / write_block、step、reset の確認、attach の dpc の読み。run は、準備（dcsr、host の
レジスタ、dpc）の前に DATA0 / DATA1 を覚え、hart を走らせる前に書き戻し、止まった後の dpc と値の読みの後にもう一度戻す。準備が
失敗したら書き戻してから stopped 3（走らせなかった）で答える。

### 1.6 そのほか

- **生のバイトの遅れ**: シリアルの口の受け方（transports §4）により、0x00 の後に来た生のバイトは、次の 0x00 が来るか入力が 200 ms 途切れた
  ときに初めて結んだ流れに届く。0x00 を含む二進の流れは、0x00 ごとに最長 200 ms 遅れる。
- **SDI と DMDATA の限界**: この 2 つのコンソールの方式は枠に番号を持たないので、線の書き込みが失われたこと（DATA0 の「受け取った」の
  0 が届かない、答えが届かない）を、probe も target も見分けられない。同じ枠が 2 回届くこと、DMDATA では答えに載せた入力の byte が
  失われることがある。重複も欠落も許されないなら dmseq を使う。
- **max_frame は経路ごと**: USB の bulk、HID、TCP の接続は `Endpoint` に渡した値（`Limits`）、シリアルの口はその値と
  `EndpointTables::serial_frame`（既定 2048、RAM の少ない石は 512）の小さいほう。window と max_inflight はどの経路も同じ値。
- **1 つの応答は max_frame より短いことがある**: 応答は、経路の max_frame と応答のバッファの小さいほうまで。ESP32-P4 / P4X の vendor bulk と HID は、
  要求が 27136 byte まで、応答は 16384 byte まで。リンク試験の source（`oep linktest` の `in`）は、応答に入る量を返す（link §2）。
- **Wi-Fi に要る max_frame**: Wi-Fi の項目を持つ probe はどの経路でも max_frame 82（`wifi_min_max_frame`）以上を答える
  （transports §7: いちばん長い値 1 つの get の応答が 18 + 64 = 82 byte）。`Settings::setWifi` は
  `Endpoint` の max_frame がそれ未満なら false を返して Wi-Fi の項目を宣言せず、Wi-Fi を持つ sketch（classic ESP32 の firmware の
  `kMaxFrame` 512、`03.Transports/WifiTcp` の 1024）は static_assert で確かめる。
- **フレームは途中で止めずに書く**: 応答と通知は 1 つの `poll()` の中で 1 フレームずつ丸ごと書き、フレームの途中でほかの仕事をしない
  （transports §2）。ESP32-P4 の vendor bulk はフレームを丸ごと 1 つのバッファに入れ、入らなければ丸ごと捨てる。止まりうるのは、host が
  読まなくなって経路のバッファが埋まったときだけである。
- **開いても再起動しない**: どの transport でも、開閉と DTR / RTS で probe は再起動しない（USB-Serial/JTAG の DTR / RTS のリセットは
  切ってある）。

### 1.7 キャプチャ（capture）と fixture

- **pretrigger の上限**（capture §3.3: max_pretrigger を超えるか samples 以上なら unsupported）:
  - ESP32-P4 の logic: トリガ付きのワンショットは PSRAM の 1 MiB のリングを使い（PSRAM の無いボードは内部の 64 KiB）、トリガの前の分は
    そこから返す。返せる量はデータの速さ（rate × w / 8）で決まる: 30 MB/s までリングの 4 分の 1（256 KiB）、それより速いと 8 分の 1
    （128 KiB）。PSRAM の無いボードは 32 KiB。トリガが来た時にトリガの前の分をまとめて写し、DMA に追いつく前にリングが回ると区画が欠ける
    ため。describe の max_pretrigger は w = 1、最も速い 160 MS/s（20 MB/s）での値（PSRAM があれば 2097152）。w が広いと少ない
    （w = 2、160 MS/s で 524288）。それを超える pretrigger は configure / query が unsupported（pretrigger の tag）で断る。samples − 1 までの pretrigger を受ける。区画は
    トリガの pretrigger サンプル前から始まる（w < 8 で byte の途中からでも。trigger_index = pretrigger）。pretrigger が溜まる前の
    トリガと force は短い区画になる（capture §3.3: trigger_index はあった分、samples はそのぶん少ない）。force のトリガはその瞬間の
    サンプル（start からの時間で決める。DMA の 1 塊を待たない）。リングはストリームをそのまま並べたものではない（DMA は
    eof_data_len = 65408 byte ごとに記述子を途中で閉じ、次の記述子の頭から続ける）ので、トリガの前の分は最近の塊の地図を通して写す。
  - classic ESP32 の logic: samples − 1 まで（describe は 59999）。
  - アナログ: RP2040 / RP2350 は samples − 1 まで（describe は 1 チャネルで 8191）。ESP32 / ESP32-P4 は区画がリングそのものなので、
    pretrigger + 129 が samples を超えるものは unsupported で断る（ドライバの 1 回の読み 128 レコードがリングの古い区画のサンプルに
    先回りする）。
- **capture-group の出来事の元**（capture §4.4）: この実装が受けるのは、1 段（count 1、時間の制限なし）、条件 1 つ（束ねたトラックの 1 つの、
  ロジックのレベルかエッジ、アナログの横切り）、rearm 0 の出来事の元だけで、ほかは受け取ったままの tag で unsupported。束ねるトラックは
  どれも linked のトリガのワンショット（ESP32-P4 の logic とアナログ。RP2 の PIO の logic と classic ESP32 の sampler は linked を持たない）。
  条件のトラックが自分のトリガとして判定し、ほかのトラック（従うトラック）は start からリングに取り続け、出来事の時刻を受けて、その時刻に
  最も近いサンプルの周りで自分の pretrigger の区画を切る（P4 の logic: その幅でリングが返せる量まで、samples 未満。アナログ:
  max_pretrigger まで、ESP32 は samples − 129 まで）。持てなければ bind が unavailable cause 2（TLV fn）で断る。
  - **出来事が届くまでの遅れ**: 従うトラックが出来事の時刻を知るのは、判定するトラックがそれを見つけて組に渡した後である。その間も従う
    トラックのサンプルはリングに入り続けるので、リングは区画と、その遅れの分と、余裕を持つ。遅れの上限は判定するトラックごとに決める:
    ESP32-P4 の logic は DMA の 1 塊（記述子 1 つ、最大 4032 byte。w = 1、1 MHz で 32 ms、最も低い 627451 Hz で 51 ms）+ 100 ms
    （loop() の 1 周の見込み）、force はすぐ分かる。アナログは変換の 1 フレーム + 100 ms。従うアナログ（ESP32 / ESP32-P4）は区画の
    バッファをリングとして samples + 遅れのフレーム + 129 に広げる（1 チャネル 16384 フレームまで）。RP2 は 16384 / チャネル数 の値の
    リング。P4 の logic は 128 KiB のリングに pretrigger と遅れの分が入ること。入らなければ bind が unavailable cause 2（TLV fn）で断る。
    例: logic 1 MHz、アナログ 20 kHz で遅れ 132 ms（2646 フレーム）: アナログの samples は 13609 まで。遅れの上限を超えて出来事が
    届いたとき（loop() が 100 ms より長く止まった）は、区画の頭が上書きされているので state 6、error 2 で止まる。
  - 束ねるトラックとその速さの合計には、トラックが共有する資源の予算がある（どこにも宣言しない。host は bind を試して知る、capture §4.3）。
- **区画の serial**（capture §2.2）: u32 で一周する。ESP32-P4 のリピートとストリーミングは、区画の情報を 255 個まで覚え（1 つは埋めて
  いる区画）、segments はその範囲で、[共通部品](https://github.com/Open-Embedded-Probe/oep-spec/blob/main/interfaces/oep-if-common.ja.md) §1.3 の通し番号のページングのとおり答える。
- **連続でない区画は出さない**（capture §2.2）: ESP32-P4 の logic で取り込みのキュー（128 個）があふれたか、DMA のリング（128 KiB）が
  まだ写していないバイトの上を回ったときは、埋めていた区画を捨て（segments に載せず、read でもストリーミングでも返さない）、トラックを
  state 6、stopped reason 2、error 2 で止める。status の write_pos はその区画の先頭、flags bit0 が立つ。それより前に終わった区画は
  そのまま読める。トリガ付きのワンショットでは、区画を写し終える前にリングが回ったとき（トリガがリングの最も古いバイトより前だった
  ときも）同じく止まる（write_pos 0）。アナログ（ESP32 の変換のあふれ、ESP32 / RP2 のリングが区画の上を回ったとき）も同じ。classic
  ESP32 の sampler はサンプルを落とさない（遅れたサンプルは slipped で示す）。
- **ESP32-P4 のストリーミング**: 埋めている区画のデータも送る（capture §2.2 が許す）。その区画で落としたら、トラックは state 6 で止まり、
  write_pos はその区画の先頭に戻る。host は受け取ったうち write_pos から先を捨てる。vendor bulk の zero-copy の経路は、送っていない
  フレームを捨てて止まる。リピートは区画の始まりで空きを決め（全部を置ける場所があるときだけ始める）、空きが無ければ区画を丸ごと
  取らず、次の区画に flags bit0。それ以外の落とし（キューやリングのあふれ）は境目でもエラー。
- **state 6 に入るときは必ず stopped reason 2**（state 2 からも、ペリフェラルの失敗も。capture §3.2）。capture-group では、組の stopped は
  そのトラックの error を持ち、ほかのトラックは組の stop と同じに止まる（stopped reason 1）。
- **type 0 のトリガの role と value は見ない**（plan に無い role でも断らない、capture §3.3）。
- **spi-target の bits**: ESP-IDF の SPI slave は、arm した length × 8 を超えて数えないので、bits は length × 8 を超えない
  （0xFFFFFFFF に届かない）。read_rx は ns の TLV を返さない（i2c-target も同じ）。部分の byte の、来なかったビットは 0 にする
  （SPI の work register には arm した tx が残っている）。
- **ESP32-P4 / P4X の spi-target の入力**: CS にはいつもパッドのグリッチフィルタ（25 ns 未満を落とす）を掛ける。SCK には、動いている間いつも
  パッドの入力ヒステリシスを掛け、configure の sck_filter（fixture §4）を選べばグリッチフィルタも掛ける（describe の sck_filter_ns は 25）。
  フィルタを掛けると、SCK の High と Low がどちらも 25 ns より長い転送だけを受ける（約 16 MHz まで）。遅い SCK の縁にひげが乗る配線
  （GPIO で SCK を作る相手）では sck_filter を選ぶ。
- **arm の答えの意味**（fixture §4: arm は次の 1 回の転送を待つ）: arm は、slave が arm した転送を持った（ドライバの割り込みが載せ、
  post_setup_cb で分かる）後に success を答える。その後に CS が有効になった転送は arm したもの。ドライバの割り込みは loop() の core で、
  そこが割り込みを止めている間（SWIO のフレーム）は待つ。2 ms 以内に載らなければ arm は failed（何も arm しない）。i2c-target の preload_tx
  も、置き場が TX FIFO に載ってから答える（バスが使用中なら、その転送の STOP で載せる: その後に始まる読み出しがその置き場で答える）。
- **classic ESP32 の spi-target と cs_setup_ns**（15000 ns）: MISO は CS が有効になってから CS の割り込み（ソフトウェア）で駆動し始めるので、
  その前に SCK を始める master は最初のビットを当てにできない（fixture §4）。線にプルアップがあれば、そのビットは 1 に読める
  （CS を下げてすぐ SCK を始める MHz 級の master では、最初の 1〜2 ビットが 1 になる）。ESP32-P4 は MISO を自分で駆動しない間を
  持たない（cs_setup_ns を宣言しない）。
- **CH32 の spi-target**（ArduinoCore-CH32RV の CH32RVSPISlave）: slave は byte を数えるので、bits は byte 数 x 8（byte の途中で
  CS が上がった転送の、来たビットの数は分からない）。CS と各 byte が割り込みなので、cs_setup_ns 5000 ns、max_clock_hz 200 kHz（コアの
  自己試験の値）。SCK / MISO / MOSI は SPI の 1 つの経路でなければならず、違えば configure が
  failed。X035 には入れない（コアの SPI slave を参照するだけで割り込みのハンドラーがリンクされる）。
- **CH32 の analog**（ArduinoCore-CH32RV の CH32RVAdcStream）: ADC はタイマーを使わずに自走するので、レートは 8 段のサンプル時間の
  どれか（起動時に最初の ADC の端子で測る。その間その端子はアナログになり、測り終えたら浮いた入力に戻す）。一番遅い段より遅いレートは
  作れない（V307 で数万回/秒、H417 で約 20 万回/秒）。値は 512 個ずつの半分で DMA から写すので、loop() がそれより長く回らないと
  半分が上書きされ、その区画は穴として渡さない（state 6、error 2）。1 区画は 16 KiB。
- **外部クロック**（capture §3.8）: どれもワンショットで即時のトリガのときだけ（ほかは configure が clock の tag で unsupported）。
  クロックの役割は plan に割り当て、サンプルの線には入らない。応答の actual_rate は 0 / 1。区画の start_ns は start の時刻で、
  不確かさは区画ができ上がるまでの時間（最初のエッジがいつ来たかは分からない。classic ESP32 は最初のエッジの時刻を測る）。
  - ESP32-P4 / P4X: PARLIO の外部クロック入力。立ち上がりか立ち下がり（両方は無い）。qualifier は level delimiter の valid 線
    （データの線が 15 本まで）。max_hz は 40 MHz と宣言。stop で途中までの区画を残す。
  - RP2040 / RP2350: もう一方の PIO に置いた小さなプログラムがエッジを待って取る。立ち上がり、立ち下がり、両方（両方は qualifier
    なし）。max_hz は 10 MHz と宣言。stop で DMA が書いた分を短い区画として残す。
  - classic ESP32: sampler の窓（割り込みを止めて 200 ms まで）がクロックの線を見続け、エッジで取る。データの線は 7 本まで
    （クロックはサンプルの bit 7 で見る）。形式 3 の delta は CPU のサイクル（timebase は CPU のクロック）。窓の間に来なかった
    エッジの分は短い区画。max_hz は 1 MHz と宣言。
- **グリッチフィルタ**（ESP32-P4 / P4X、capture §3.8）: GPIO のピンフィルタをデータの線ごとにかける。幅は 25 ns だけ（PLL_F80M の
  2 サイクル。それより短いパルスを捨て、ちょうど 25 ns は通す）。flex フィルタ（窓を選べる）は使わない。遅くて雑音の乗った縁
  （45 kΩ のプルアップの I2C）では、クロック源によらず、出力が入力に従わなくなるか発振し、データが黙って欠けるため。フィルタは
  pad のものなので、かけている間は同じピンを読むほかの fn にも効く。
- **入力のヒステリシス**（ESP32-P4 / P4X、capture §3.8）: configure が 1 と言ったとき、データの線の pad のヒステリシスを入れる（既定は
  切り）。遅い縁の揺れが短いパルスとして写るのを減らし（45 kΩ の I2C で、SCL の縁が理想の 1000 に対して、無しで 1108〜1142、有りで
  1008〜1014）、トリガが揺れで誤らない。その代わり、しきい値を一瞬だけ越える本物のパルスは写らなくなる（同じ線で、コントローラに
  20〜40 ns に切られた SCL の High が写らなかった数が、450 発中 2〜4 から 6〜8 に増えた）。縁の位置はしきい値の分だけ遅れる（約 50 ns）。
  10 MHz までのきれいな縁では幅も数も変わらない。plan を外すと切る。
- **analog の形式 2**（capture §1.4）: ワンショットだけ（ストリーミングで求めれば configure が format の tag で unsupported）。区画は取った
  フレームのまま持ち、read が求めた範囲のブロックをその場で作る。ブロックの長さ L は 256 まで（D も 256 まで）。
- **I2C / SPI の controller**: 線は GPIO で動かし、時間は ESP32 では CPU のサイクル、ほかでは micros()（1 µs 刻み、250 kHz まで）で数える。
  割り込みは半周期や CS の時間を延ばすだけで縮めない。エッジの時刻は、そのエッジを書き込んだ時点で取る（ESP32 の GPIO の書き込みは約 300 ns
  後に戻るので、戻った時点から数えると、半周期ごとにその分だけ延びる）。時間を刻む部分は ESP32 では内部 RAM に置く。
  - SPI の SCK の上限: ESP32-P4 は 750 kHz（GPIO の読み書きがそれぞれ約 300 ns かかり、半周期に書き込みと読みが入る。1 MHz を
    頼むと 768 kHz になる）。classic ESP32 は 2 MHz と宣言。
  - I2C の SCL の high は、SCL を離して high を読めた時点から数える（UM10204 の主のクロックの同期と同じ。読みにかかる時間は差し引く）。
    立ち上がりの遅い線では周期が延びる: P4X の内部のプルアップだけでは、400 kHz を頼むと約 307 kHz、100 kHz は約 93 kHz。
    内部のプルアップは弱く、SDA の立ち上がりに 1 µs 以上かかるので、400 kHz（Fast mode）では外付けのプルアップを使う。

## 2. 起動と更新

### 2.1 boot guard（止まったままにしない）

- RP2040 / RP2350: ハードウェアの watchdog（3000 ms）を、loop() が回っている間だけタイマー（250 ms ごと）で餌をやる。loop() が
  max_op_ms + 5000 ms（15000 ms）回らなければリセットする。panic と HardFault は、device を bus から外してからチップをリセットする。
- ESP32 / ESP32-P4: panic と割り込みの watchdog（300 ms）はチップをリセットする（core の sdkconfig）。loop() は task watchdog
  （15000 ms）の下で走る。
- ESP32-P4 / P4X の USB の見張り: loop() は回っているのに HS の USB の device だけが止まったとき、device を bus から外してからチップを
  リセットする。止まったと見るのは、controller の出したイベントを割り込みが 5 秒続けて処理しない、割り込みの渡したイベントを USB の
  タスクが 5 秒続けて受け取らない、一度アドレスをもらった device が、bus が動いている（SOF が来ている）のに合わせて 10 秒アドレスを
  もらえない、のどれか。100 ms ごとに見て、一度でもそうでなければ数え直す。host が何も送らない間は、止まっていても分からない。
  割り込みかタスクの停止は次に host が何かを送ったときに、endpoint 0 だけの停止は次に host がバスをリセットしてアドレスを付け直そうと
  したときに分かる。ケーブルを抜いた、suspend した、host が一度もアドレスを付けていないときは数えない。
- **safe boot**: firmware 自身が落ちて終わった起動（RP2: `BootGuard::crashed()` が印を付けた watchdog のリセット。ESP: panic、割り込みの
  watchdog、task watchdog、CPU lockup）が、前の起動から 30 秒以内に来たら 1 つ数える。3 回続いたら、その 1 回の起動は safe boot: 保存した設定の素通し（console §2.1）の attach と、それに乗るコンソールを始めない。
  30 秒動いた起動、firmware が自分でした再起動、ほかのリセット（電源投入、リセットのピン、外からのリセット）は数を 0 に戻す。
  RP2 では再起動はどれも watchdog のリセットで、印の無いもの（picotool、boot ROM、debugger）は外からの再起動として扱う。割り込みを
  切ったまま止まった RP2（餌のタイマーも止まり、印を付ける前に watchdog が落とす）は、外からの再起動と区別できない（数えず、印も付けない）。
- **USB の門**: 自分の USB の device を transport にする probe は、host が device を 1000 ms 構成したままになってから、host が居なければ
  起動から 5000 ms 後に、保存した素通しの attach を始める。

### 2.2 前の起動の終わり方（firmware の文字列、この実装の動き）

fn 0 の describe の firmware は、版の後ろに、前の起動を何が終わらせたかを括弧で付ける: `<version> (<note>)`。note は
`<reset> at <n> s` か、`update to <slot> did not reach setup: <reset>`（更新した image が setup() に届かなかった）。`<reset> at <n> s` は
firmware が意図しなかったリセット（落ちた、止まった）と brownout だけ: ESP は panic、task-wdt、int-wdt、cpu-lockup、brownout、RP2 は crash
（`BootGuard::crashed()` が印を付けたもの: panic、HardFault、loop() の停止）、ESP32-P4 / P4X の USB の見張り（§2.1）は `crash at <n> s: usb ...`。
`usb` の後ろは止まり方で、`irq`（割り込み。GINTSTS、GINTMSK、DAINT、GAHBCFG）、`task`（USB のタスク。FreeRTOS の状態と、その
スタックにあるコードのアドレス。build の ELF と addr2line で関数が分かる）、`ep0`（endpoint 0。GINTSTS、DOEPCTL0、DOEPINT0、DOEPTSIZ0）。電源投入、probe が自分でした再起動、外からのリセットの後は
何も付けない。外からのリセット: リセットのピン（esptool の DTR / RTS を含む）、USB-Serial/JTAG のリセット、debugger の JTAG リセット、
probe がしていない software の再起動、panic の無い RTC watchdog のリセット（esptool の watchdog リセット）、RP2 の印の無い watchdog
のリセット（`picotool load -x` などの再起動、boot ROM、debugger）。

- 版を完全一致で比べる道具は、最初の空白から後ろを外して比べる。
- describe は宣言だけで（core §7.3）、仕様はこの印を定めない。この実装は印を firmware の文字列に残す（実装の動きで、仕様の
  規則ではない）。host は firmware を自由な文字列として扱い、印に頼らない。

### 2.3 DFU で更新した image（ESP32-P4）

DFU で書いた image は、起動したときに確定する（試しの期間は無い）。arduino-esp32 の initArduino が setup() の前に image を valid に
する（esp_ota_mark_app_valid_cancel_rollback）ので、その後の panic、watchdog、brownout、host の列挙し直しで前の image に戻ることはない。
bootloader がまだ前に戻しうるのは、新しい image が自分の確かめに通らないときと、core が確定する前にリセットが来たときだけで、そのときは
§2.2 の `update to <slot> did not reach setup: <reset>` が付く。壊れた image は ESP32-P4 の USB-Serial/JTAG と esptool で戻す。classic ESP32
と RP2040 / RP2350 には、動いている firmware からの更新は無い。

### 2.4 restart（`oep.probe.restart`）

restart の応答の後、probe は応答を送り終えてから再起動する（ESP: esp_restart。RP2: watchdog のリセット、60 ms 後）。target は reset せず、
止めていた hart は止めたまま。restart_max_ms は §1.1。

### 2.5 保存

設定は probe の LittleFS（ESP32 / ESP32-P4 はパーティション `spiffs`、RP2040 / RP2350 は FS の領域）のファイル `/s` に保存する。
全体を `/s.w` に書いてから `/s` へ名前を変えるので、電源断の後には前の保存か新しい保存のどちらかが残る（core §13.7 の推奨）。
FS の領域が 3 回試してもマウントできないときは、領域を初期化する。そのときの保存は無いもの（storage_state 0）になる。firmware の通常の書き込み（arduino-cli upload）は FS の領域を消さない。

### 2.6 メモ欄（`oep.probe.memo`）

- max_object は 2048 byte。max_objects は FS のブロックの数から 12 を引いた数で、64 で頭を打つ（RP2040 の 256 KB では 52、
  RP2350 と ESP32 では 64）。残した 12 ブロックは、FS の管理、書きかけのファイル、設定のファイルとその写しに使う。メモ欄が満杯でも設定は保存できる。
- オブジェクトは `/m/<名前の CRC-32>.<n>` のファイル（同じ CRC-32 の名前が 8 つまで）。write は仮のファイル `/m/w` を開いたまま書き、
  最後の write で CRC-32 を確かめてから名前を変えて置き換える。電源断の後には、前のオブジェクトか新しいオブジェクトが残る
  （oep-if-memo §3 はそれより弱いことを許す）。書き終えるまで、前のオブジェクトはそのまま読める。
- FS をマウントできない build（FS の領域の無い RP2 の build など）は、メモ欄を出さない。CH32 はメモ欄を持たない。

## 3. 線の PHY ごと

### 3.1 RVSWD / SWIO

- **立て直し**: 線が 300 µs 以上休んだ後の最初のフレームの前に DMSTATUS を読む。失敗したか、authenticated の立った「見つかった」で
  なければ、設定の組（DMI 0x7E、0x7D に 0x5AA50400）を 2 回送り（wake のパターンは無し）、DMSTATUS をもう一度読む。それでも戻らない
  線に wake のパターンを送るのは、connection が無いときと、attach と reset の op の中だけ（§1.2 の「target の状態を変えない再試行」）。
- **dmactive の後**: dmactive を書いた直後に、同じ速さで設定の組をもう 2 回書く。
- **受け入れ**: 速さは DMSTATUS を続けて 1000 回読んで同じ値とパリティが得られたら受け入れ、書き込みは scratch のレジスタ（PROGBUF0）への
  書き込みと読み戻しを 256 回往復して一致したら受け入れる。速さの探索は最も遅い速さの読みから始め、速い方へ進める。
- **長い形（85 クロック）**: attach は、まず長い形で DMCONTROL を読む（CH32V103 は長い形にしか答えない）。答えた相手とは、その接続の間ずっと
  長い形を使い、短い形を送らない。答えなければ短い形に移る。
- **遅いクロックの相手**: CH32V103 は、フラッシュが空のときやリセットの直後（プログラムがクロックを上げる前）は 8 MHz の HSI で動き、
  答えがクロックのエッジから約 1.2 µs 遅れる。速さの表のいちばん遅い半周期（500 ns）では答えが読み取りのエッジに重なるので、長い形の
  問い合わせと、リセットの後の速さの選び直しは、500 ns で答えがなければ 1000 ns、2000 ns でも試す。見つかった周期を、その接続の
  いちばん遅い周期にする（次の attach や選び直しは、表の周期から試し直す）。その間の書き込みは遅い（6.4 KB で約 12 秒）。

### 3.2 SWIO（classic ESP32）

- ビットの時間は CPU のサイクルで数える: 1 は low 262.5 ns、0 は low 862.5 ns、high は 262.5 ns。0 のビット 1 つの時間（low と high の合計、1125 ns）から決まる速さを min_clock_hz に宣言する（wire はこの速さだけで動く）。
- low の駆動をやめた後と 0 を読んだ後に、30 ns 以下の充電のパルスで線を high に駆動する。
- attach の最初のフレームの前に、線をプルアップだけにして 2 ms おき、low に読めれば target は無いとする。
- フレームの間、割り込みを止める（多くても 200 µs）。

### 3.3 SWD（RP2040 / RP2350）

- 速さは読んで選べないので、`min(max_speed, describe の max_clock_hz)` から始める。最も遅い速さは 10 kHz（max_speed の無い scan も
  これで試す）。
- 線の再試行では line reset と dormant からの wake をやり直す。

## 4. platform ごと

### 4.1 classic ESP32

- **core の割り当て**: loop()（OEP のすべて、SWIO の線、sketch が付ける割り込み: UART0、fixture UART、SPI / I2C の device、ADC）と
  Arduino の events は core 0 で、Wi-Fi の driver と TCP/IP の stack（core の build が core 0 に固定）と同じ core。core 1 は logic の
  sampler だけが使う（`examples/Firmware/OepProbe` の profile esp32 は `LoopCore=0,EventsCore=0`。Wi-Fi の build は、ほかの割り当てを
  `#error` で断る）。sampler は start を呼んだ core（loop() の core）と違う core で動く。loop() は 50 ms ごとに 1 tick 休み、core 0 の
  idle task（task の watchdog が見る）を回す。
- **キャプチャの窓とデバッグの線**: logic の sampler は、窓の間（即時で最大 200 ms、トリガの探索は 1 回の区切りが最大 250 ms）、core 1 で
  割り込みを止めて GPIO を読み続ける。同じ周辺のバスを使う SWIO のフレームは、その間ずれうる（SWIO にはパリティが無く、DMI の書き込みは
  読み戻されないので、線の上で分からない）。
- **規則: 即時のキャプチャの窓と、SWIO の線の行き来（要求もコンソールも）は同時に起きない。** 即時（trigger type 0）の窓がサンプルして
  いる間、SWIO のフレームは 1 つも出ない: 要求（riscv-dm、線の op）は窓が終わるのを待ち、コンソールは DMSTATUS も DATA0 も読まない（線の
  番を断られ、窓が閉じた後の poll で読む）。窓は進行中の要求が終わるのを待ってから開く。即時の窓の長さは samples ÷ 実際の rate で、
  configure が samples を 200 ms 分に切り下げる（actual_samples。300 kHz で 60000、100 kHz で 20000）ので、窓は最長 200 ms。だから**キャプチャを始めた後に送ったコンソールの
  コマンドやデバッグのリセットは、即時のキャプチャには写らない**（窓が閉じてから target に届く）。
- **トリガの探索**: 区切り（1 回が最大 250 ms）の中は同じく線を通さないが、その中で線に番を譲る: 要求が線を待てば次のサンプルで
  （区切りごとに何度でも）、コンソールの読みが断られれば区切りごとに 1 回、最大 5 ms（`kWireTurnMs`）。番の間も sampler は読み続け、
  フレームはそれと 1 つずつ交互に通る（フレームの間は読まず、その後で遅れを取り戻す: そのサンプルは遅れ、区画に入れば slipped）。
  コンソールは送るものを target に渡し終えたら番を早く終える（target はその後、線の行き来の無いところで動く）。区切りと区切りの間の
  すき間（約 1 ms、割り込みを戻して core 1 のタスクを回す）には線を取らせない（そこで送ったコマンドで target が動くと、誰もサンプル
  していない）。トリガが立った後の区画の残りは排他（番の中で始まっていた要求はフレームごとに続く）。arm の後で target に何かをさせて、
  それを写したい host は、トリガを使う: arm してからコマンドかリセットを送ると、それは番の中で target に届き、それが起こす出来事で
  トリガが立ち、キャプチャに写る。区切りの最初のサンプルからトリガを見る（エッジは 2 つ目から）: プリトリガの分がまだ溜まっていない
  ときは区画が短く、trigger_index が小さい（capture §3.3）。見逃すのは、すき間に来た出来事と、フレームの間（1 つ約 60〜150 µs）に
  始まって終わるパルス。
- **探索の中の背景の線**: 探索の中で番を取るのは、host の要求（線を待てば 64 サンプル以内）とコンソールの読み（区切りごとに 1 回）
  だけ。probe が自分で線を使う仕事で、待っている要求の無いもの（保存した素通しの attach とその再試行、生存確認の DMSTATUS の読み
  （retry_ms ごと）、コンソールの attach のやり直し）は、sampler の窓（即時の窓とトリガの探索）が開いている間は線を取らず、番も
  求めない。窓が閉じた後の最初の poll で行う。トリガを長く待つ間はその分遅れる（素通しの生存確認の間隔は
  仕様が決めない）。こうしないと、背景の線のフレームの間 sampler が読めず、区画が slipped になる。
- **番の中のフレームの長さ**: SWIO のフレームは、sampler が合図を受けてから数命令で core 0 の割り込みを止め、フレームの終わりの合図
  （frameEnd）の後で戻す。sampler が待つのはフレームそのもの（読み約 60 µs、書き約 46 µs）だけで、間に入った割り込みや task（Wi-Fi の
  driver は loop() より優先度が高い）の分は待たない。
- **宣言（トリガのキャプチャの slipped）**: トリガの探索の中で SWIO の線を使うもの（番を取った host の要求、区切りの初めのコンソールの
  読み）があると、そのフレームの間のサンプルは遅れ、区画に入れば slipped が立つ。radio の有無に依らない。区画のデータは正しく、遅れは
  slipped で示す（滑らなかったとは言わない）。線を使うものが無ければ、rate_range の中で即時と同じく slipped は出ない。
- slipped は、本当に遅れたサンプル（割り込みや周辺のバスの待ち、番の中のフレーム）が区画に入ったときだけ示す。即時の窓と、トリガの後の
  区画の残りには、新しいフレームは入らない。
- コンソールの読みを窓の間止めることは、仕様（console §3）の規則に反しない（読む間隔を決めない）。target の側では、SDI / DMDATA は
  その間書き込みを待つ。dmseq の target は待たないので、読まない間が 100 ms を超えると、その間の書き込みを捨て、次のデータのフレームの D で
  示す（コンソールのストリームには lost の印が付く）。
- **割り込みを止める長さは時計で区切る**: 割り込みを止めている 1 回（即時の窓、探索の区切りとトリガの後の残り）は、サンプルの数では
  なく時計（cycle counter）で最長 250 ms（`kOffNs`、割り込みの watchdog は 300 ms）に区切る。速いレートではサンプルが遅れると取り戻せないので、
  番の中のフレーム、トリガの時に線を使っていた要求の続くフレーム、もう一方の core や radio の DMA のバスの待ちが、その分だけ 1 回を延ばす。
  探索の区切りは「1 回の長さから区画の
  残りの名目の時間を引いた分」で終わる。区画（即時の窓も）がその長さに達しても読み終えていなければ、そこで終える: **samples は configure の
  値より少なく、slipped が立つ**（サンプルが遅れていたため）。トリガの位置と trigger_index は正しい。
- **radio が点いていても限界は同じ**: sampler の窓は radio の core（core 0）を止めないので、radio のための区画や 1 回の長さの制限は
  無い（区画は最大 60000 サンプル、1 回は最長 250 ms、探索のすき間は約 1 ms。Wi-Fi の有無で変わらない）。radio の行き来（Wi-Fi の
  driver が core 0 で動き、周辺のバスを使う）でサンプルが遅れることはあり、そのときは slipped が立つ（データは正しいと言わない）。
- **レートの範囲**: rate_range は 1 kHz〜300 kHz。上限は、即時の窓と、SWIO の行き来の無い force の
  キャプチャが slipped 無しで通る最も速いレートの少し下に余裕をとった値。samples は 200 ms 分に切り下げる（窓は 200 ms 以内、探索の
  区切りは区画の残りの後に 50 ms 以上の探索を持つ）。300 kHz で 200 ms は 60000 サンプルで、これが区画の最大（describe の max_samples、
  max_pretrigger は 59999）。低いレートは 1 サンプルの余裕を増やす。GPIO32..39 を含む plan も同じ範囲（1 サンプルに読むレジスタが 1 つ
  増えるが、1 MHz まで間に合う）。
- **1 サンプルの手間**: 即時の窓とトリガの探索は、1 サンプルに同じことをする（ゲートの印を見る、時計とサンプルの時刻を比べる、待つ、
  GPIO.in を読んで表で詰める、置く）。探索は、それに加えてトリガの判定だけ（エッジ: 前のレベルとの比較、レベル: 比較）。区切りの時計、
  線の番、control（force と中止）は 64 サンプルごとに見る（force と番は最大 64 サンプル待つ: 300 kHz で 213 µs）。毎サンプル見ると、共有の語の読みで探索が即時より遅くなる。
- **sampler の task の優先度は 17**（core 1 にはほかに重い task が無い。sketch が sampler と同じ core で TCP/IP の stack（18）や Wi-Fi の
  driver（23）を動かすときに、それらを先にするため）。
- fixture UART の受信の割り込みは loop() の core（sampler と別）で、FIFO の閾値は 32 byte。速さは 2000000 bps まで。
- i2c-target: slave の周辺に START の割り込みが無いので、書き込みは STOP でだけ区切る。repeated START でつないだ書き込みは、STOP までが
  1 つのフレームになる（fixture §3 では START でも区切る）。

### 4.2 ESP32-P4

- **USB の device のスタック（TinyUSB の DWC2）**: EspUsbDevice が使う TinyUSB の DWC2 のドライバは、control 転送の status stage の間に
  次の SETUP が届くと panic する（upstream の不具合）。P4 では panic はチップのリセットになるので、host には device が bus から外れて列挙し
  直し、boot_id が変わったように見える（firmware の文字列には `panic at <n> s`、§2.2）。セッション、資源、保存していない設定は失われる。
  host は boot_id の変化で知り、開き直す。
- fixture UART の受信の割り込みは core 0（loop() は core 1）で、FIFO の閾値は 32 byte、ドライバの受信のバッファは 16 KiB。2000000 bps まで。
- i2c-target: ESP-IDF の slave ドライバ（v1）は受けた byte の数を知らせず、送信は区切りの無い流れなので、この実装は周辺の割り込みを
  自分で受け、トランザクションの byte を数え、TX FIFO を置き場から埋める（空なら 0xFF）。チップの FIFO の癖（読み出しの最後に余分な byte を
  出す、など）はこの実装が吸収する。stretch は 100000 µs まで（max_stretch_us）。
  nack_from（features bit1）は P4 だけが持つ。受けた byte の ACK の前で SCL を止め、その割り込みで ACK か NACK かを決めるので、
  nack_from を使う間は byte ごとに割り込みの遅れの分だけ SCL が延びる（最大約 50 µs）。アドレスの byte はいつも ACK する。
  書き込みは STOP と START（repeated START を含む）の割り込みで区切る。START の割り込みが、次のトランザクションの最初のデータの byte が
  届くまで（アドレスと合わせて 18 クロック）より遅れると、その byte は前のフレームに入る。

### 4.3 RP2040 / RP2350

- fixture UART: PL011 の overrun は、poll() で UARTRSR.OE を読んで lost（overflow）の印にする。FIFO の残りは 28 byte（2000000 bps で 140 µs）。
- 保存は LittleFS のファイル（§2.5）。書く間、ほかの要求に答えない（max_op_ms のうち）。

## 5. host と変換器の側（この実装の利用者のために）

- **USB-UART の変換器**（UART bridge の口。CH340 の類）: 続けて流れる probe → host のバイトを、長い流れ（max_frame いっぱいの応答が
  続く書き込み、キャプチャの読み出し）で落とすことがある。短い確かめは通っても、長い転送で壊れる。測った変換器（CH340、FTDI 互換を名乗る
  CH552）では、921600 bps で 9 KiB ほどの書き込みのたびに max_frame いっぱいの応答が 1〜4 個壊れ、500000 bps はどちらでも壊れなかった。
  実用の速さは **500000 bps**。CH340 は 115200 でも数秒まとめて 0〜10 % を落とすことがある。
  フロー制御が無いので、壊れたフレームは host が同じ corr で送り直す（probe の送り直しの表が二重の実行を防ぐ）。
- **Linux の cdc_acm**: probe → host の burst が約 8 KiB を超えると、エラーなしに黙って失う。oep-client-python は、同時に待つ応答の量を
  6 KiB、購読の min_bytes を 2 KiB に抑える。

## 6. TCP と Wi-Fi（classic ESP32）

OEP を TCP で運ぶ（oep-spec transports §1、§2、§3）。待ち受ける port は probe が決める（この実装の値をここに書く）。見つけ方（DNS-SD の
`_oep._tcp`、TXT `unit_id`）は transports §3、Wi-Fi の項目は transports §7 が定める。
TCP の probe が自分を知らせるかは probe が選ぶ（transports §3）。この実装は知らせる。
TCP は信頼できる手元のネットワークか、認証したトンネルの中でだけ使う（OEP は認証を持たない、transports §1、security §1）。

### 6.1 経路

- **port は 7450**（`src/firmware/Esp32.h` の `kTcpPort`、`03.Transports/WifiTcp` の `kPort`）。待ち受けの socket 1 つが fn 0 の describe の
  経路 1 つ（kind 6、interface 0xFF）。classic ESP32 の firmware では UART bridge が 0、TCP が 1。待ち受けは、ほかの経路をすべて足した後に
  足す（`Endpoint::addTcpListener`。後から足す経路は断られる: シリアルの口の index が describe の index のままであるため）。
- **同時の接続は 3 つ**（`TcpListener<3>`）。どの接続も別の経路で、confirm の transport TLV は 1 を返す。max_frame / window / max_inflight は
  接続ごとに同じ値（classic ESP32: 512 / 1024 / 2）。4 つ目の接続は受けてすぐ閉じる。
- 接続ごとに受けの 1 KiB と送りの 6 KiB のバッファ。1 回の poll の応答は flush でまとめて送る（長さと本体が 1 つの segment で出る）。送りの
  バッファは、window を守る host がその接続に待たせうるものすべて（max_inflight 個の応答、push の queue 1024 byte と push 1 つ、event の
  queue）が入る大きさ（firmware の static_assert）: そういう host には、ネットワークがどれだけ止まっても（Wi-Fi の再送で数秒）probe は
  待たず、接続を閉じない。window を越えて送る host のときだけ、バッファがいっぱいで socket が 2000 ms（`TcpSlot::kWriteWaitMs`）受け取らな
  ければ、その接続は死んだとして閉じる（読まなくなった host に probe が止められない上限）。TCP keepalive: 10 s 黙ったら 5 s ごとに 3 回、答えが無ければ閉じる。
- max_frame を超える長さを読んだら、その接続を閉じる（transports §1）。フレームの途中の休みでは読み直さない（transports §2）。
- 接続が閉じても、セッション、ロック、購読、送り直しの表は残る（transports §3）。閉じた接続に送るはずの応答と通知は捨てる。同じ slot に
  来た次の接続は、前の接続の通知を受けない（読みかけのフレームも捨てる）。同じ session id の open が別の接続から来れば、lease を始め直し、
  通知はその接続に移る（core §6.2）。
- restart（`oep.probe.restart`）: 応答を送った後、待ち受けを閉じ（再起動する前の probe が新しい接続を受けないように）、送りのバッファを
  socket に渡し、100 ms 待ってから再起動する。**restart_max_ms は Wi-Fi の build で 15000**: 起動、接続、アドレスまでで、応答から
  新しい接続の confirm が答えるまで ATOM で数秒かかる。その倍。設定の前の方の entry が
  つながらないと、1 つあたり最長 15 s 延びる（§6.3）。

### 6.2 見つけ方（mDNS、transports §3）

- host 名 `oep-<unit_id>.local`、service `_oep._tcp`（port 7450）、instance 名 `OEP <unit_id>`、TXT `unit_id=<unit_id>`。
  host は名指した unit_id の probe を、ほかの経路と同じく describe の unit_id で確かめる。
- アドレスは、ほかの経路（シリアルの口）から fn 0 の network（transports §7.3）でも分かる。

### 6.3 Wi-Fi の設定（core の設定の Wi-Fi の項目、transports §7）

ビルドに認証情報は入れない。どのネットワークに入るかは probe の設定で、ほかの項目と同じく set / save / unset する。項目の形と規則は
oep-spec の transports §7。この実装の値と動きは次のとおり。

| 何 | 値 |
|---|---|
| `wifi.{}.ssid`、`wifi.{}.passphrase`（secret） | key は entry（index、0〜3。setting の keys が 4） |
| `ipv4.{}.mode` / `address` / `prefix` / `gateway` / `dns` | key は netif（1 = `wifi`、この実装の唯一の口） |
| network（fn 0 の op 0x25） | tcp_port と netif ごとの様子（state、entry、reason、rssi、アドレス）。transports §7.3 |

- ssid は 1〜32 byte。passphrase は 8〜63 byte の 0x20〜0x7E か 16 進の 64 文字（ほかは malformed）。値が無ければ開いたネットワーク。
- **passphrase は secret**: get は data を返さない（len 0）。set の len 0 は今の値のまま（値が無ければ malformed）。network にも出ない。
- 保存はほかの設定と同じ LittleFS のファイル（暗号化しない）。flash を読める人には読める。
- 動き（時間はこの実装の選び方。仕様は間隔を probe に任せる、transports §7）: set か起動時の適用の 300 ms（`kApplyDelayMs`）後
  （set の応答が先に出る）に、entry を index の順にすべて試す（scan で飛ばさない: 隠した SSID は scan に出ないため）。1 つあたり最長 15 s
  （`kTryMs`。driver がネットワークが無い、認証の失敗と知らせればそこで次へ）。最初に IPv4 のアドレスが来たものを使う。全部だめなら 5 s
  （`kRetryMs`）待って初めからやり直す。つながった後に切れたら、すぐ初めからやり直す。使っている entry を変えるか消す set / unset は、応答を送ってから（300 ms 後）切って初めからやり直す。使っている entry が変わらない set では切らない（新しい並びは次にやり直すときに使う）。つながっていない間（試している、待っている）の変更は、300 ms 後に初めからやり直す。entry が 0 個なら
  radio を止める。modem sleep は切る（要求が次の beacon まで待たされないように）。Wi-Fi の driver 自身の保存は使わない。
- 失敗の reason は driver の理由を丸めたもの。passphrase も SSID もログに出さない（UART は OEP の経路でログを出さない、probe guide §3）。

### 6.4 測った値（M5Stack ATOM、家庭の AP。およその値）

- clock の往復: 中央値で約 10 ms、ときどき数十 ms。
- `oep linktest`: 数十〜100 KB/s ほど。壊れも失いも無い。UART の 115200（約 11 KB/s）より速い。
- 2 つ in flight で max_frame いっぱいの応答を続けると、ときどき 1〜2 s（最長 4 s）答えが止まってから続きが来る（Wi-Fi の再送。Windows から
  直接でも同じ）。答えは失われない。host の TCP の待ち（oep-client-python は 15 s）はこれを越える。
- 2 つの接続: 一方が open、もう一方の open は locked、lock_state で持ち主が見える。接続が閉じてもロックは残り、別の接続から同じ id の
  open で続けられる。シリアルの口も同時に答える。
- 起動から接続まで: 約 4〜7 s（scan、接続、DHCP）。

### 6.5 限界

- **sampler の窓**: logic の sampler は core 1 で窓の間その core の割り込みを止める。Wi-Fi と lwIP の task は core 0 なので、TCP は
  窓の間も止まらない（§4.1）。
- **コンソールの返事の遅れ**: Wi-Fi のネットワークの止まり（再送で 1〜4 s、§6.4）と、radio が点いているときの UART0 の損失（下）は、
  コンソールの返事（console の通知）も同じだけ遅らせ、または落とす。host はコンソールを待つ時間をそれより長くし（4 s を越える）、
  通知の seq の飛びは read で読み直す（console の read は消費しない）。
- **radio が点いているときの UART0 の損失（classic ESP32）**: Wi-Fi に接続していると、UART0 の probe → host の流れ（500000 bps）で、
  フレームまるごとの失いが Wi-Fi の無い build の数倍に増える（どちらも数 % 未満）。シリアルの口を Wi-Fi と一緒に使うときは、host の
  送り直しで回復する前提にする。
- Wi-Fi の無い build（`begin<oep::kDefaults & ~oep::kWifi>()`）は、大きさも RAM も大きく減り、wifi の項目を持たない（describe の items に出ない）。
- **ESP32-P4** は radio を持たない。arduino-esp32 には別のチップ（ESP32-C6 など）を SDIO で使う ESP-Hosted の道があるが、この firmware は
  使わない（`OepWifi.h` は SOC_WIFI_SUPPORTED のチップだけ）。
- **ESP32-S3 ほか**（`src/firmware/EspSoc.h`）: radio を持つチップでも、この firmware は Wi-Fi を使わない。
- **RP2040 / RP2350**（Pro Micro RP2350 を含む）: Wi-Fi なし。Pico W / Pico 2 W の CYW43 は使わない。WCH CH32 も Wi-Fi なし。
- IPv4 だけ。TLS も認証も無い（OEP の外。要るならトンネルの中で使う）。
