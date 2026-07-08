# WAV Library

Put common prompt WAV files here, grouped by voice profile:

```text
tools/wav_library/<voice_profile>/<phrase_key>.wav
```

The serial speech bridge tries this library before cloud TTS. Generate these
WAV files with the same voice ID or reference voice used by cloud TTS.

Useful starter keys:

```text
hello_world.wav
vision_pedestrian_center_single.wav
vision_pedestrian_left_single.wav
vision_pedestrian_right_single.wav
vision_pedestrian_center_multiple.wav
scene_obstacle_center_warning_turn_left_0p8m.wav
scene_obstacle_center_warning_turn_right_0p8m.wav
scene_obstacle_center_critical_stop_0p5m.wav
```
