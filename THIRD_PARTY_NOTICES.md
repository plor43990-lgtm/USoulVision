# Third-party model notice

USoulVision's automatic character detector uses the Cheetah YOLO26n checkpoint from:

- Project: https://github.com/rolpon-cpp/roblox-yolo-detector
- File: models/rblx-yolo-cheetah.pt
- Model purpose: detect Roblox characters, NPCs and custom rigs in screenshots.
- Model licence: GNU Affero General Public License v3.0 (AGPL-3.0).

The model file is downloaded by the Windows build workflow and exported to ONNX; it is not committed to this repository.

The upstream repository's README, training details and full licence are available at the links above. The model is not trained specifically on Unwavering Soul, and its detections must be validated in the target game before they are used for navigation or combat. The "likely local player" label is a screen-position heuristic, not a semantic identity guarantee.
