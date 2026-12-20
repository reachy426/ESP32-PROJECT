# 离线修音实验（macOS，C11）

在 `pitch_lab` 目录运行，需 Xcode Command Line Tools 和 Homebrew：

```sh
brew install pkg-config libsndfile
make
make run
```

`run_lab` 读取 `audio/` 中的四段 48 kHz 合成歌声和 `notes_ground_truth.csv`，将修音 WAV、音高曲线、升四个半音的对照音频和 `report.txt` 写到 `out/`。`clean` 是基准，`dry` 和 `wide` 有不同程度的跑调，`breath` 用于检查呼吸声误判。报告中的耗时是 Mac 的离线处理时间，不是 ESP32 的延迟。

可选：重新合成测试音频。默认运行 `./make_test_audio` 会覆盖 `audio/` 中的样本和标注。要保留原样本，指定其他目录：

```sh
./make_test_audio --voice female --song yesterday --seed 123 --out out/female
```
