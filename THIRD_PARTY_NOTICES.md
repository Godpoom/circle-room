# Third-party components

Circle Room's own code is under the MIT License ([LICENSE](LICENSE)).
Circle Room bundles the components below. Each stays under its own license; the **full license
texts are in the [`LICENSES/`](LICENSES) folder**, which also ships inside every release zip.

## Libraries (in `third_party/`, compiled into `CircleRoom.exe` or shipped next to it)
| Component | License | Full text |
|---|---|---|
| [GLFW 3.4](https://www.glfw.org/) | zlib/libpng | `LICENSES/GLFW-zlib.md` |
| [Dear ImGui 1.91.8](https://github.com/ocornut/imgui) | MIT | `LICENSES/DearImGui-MIT.txt` |
| [stb_image / stb_image_write](https://github.com/nothings/stb) | MIT or public domain | `LICENSES/stb-MIT-or-PublicDomain.txt` |
| [LibRaw 0.22.3](https://www.libraw.org/) (camera RAW decoding, compiled into `CircleRoom.exe`) | CDDL-1.0 (LibRaw is dual-licensed LGPL-2.1 / CDDL-1.0; Circle Room uses it under CDDL-1.0). Its unmodified source is in `third_party/libraw` of this repository and at https://github.com/LibRaw/LibRaw | `LICENSES/LibRaw-CDDL-1.0.txt`, `LICENSES/LibRaw-COPYRIGHT.txt` |
| [nanosvg](https://github.com/memononen/nanosvg) (SVG layers; patched so unitless gradient coordinates are fractions) | zlib | `LICENSES/nanosvg-zlib.txt` |
| [ONNX Runtime](https://github.com/microsoft/onnxruntime) (`onnxruntime.dll`) | MIT, plus its own third-party notices | `LICENSES/ONNXRuntime-MIT.txt`, `LICENSES/ONNXRuntime-ThirdPartyNotices.txt` |
| [DirectML](https://www.nuget.org/packages/Microsoft.AI.DirectML) (`DirectML.dll`) | Microsoft DirectML license (redistribution in Windows apps allowed, section 1a) | `LICENSES/DirectML-*.txt` |
| Microsoft Visual C++ runtime 14.44 (`ai/msvcp140.dll`, `ai/msvcp140_1.dll`, `ai/vcruntime140.dll`, `ai/vcruntime140_1.dll`) | Visual Studio 2022 Community licence, "Distributable Code" | see note below |

## Fonts (folder `fonts/` of the Portable zip)
About 110 font families from [Google Fonts](https://github.com/google/fonts) (fetched with `tools/fetch_fonts.py`). Each family's folder holds its own licence: SIL Open Font License 1.1 (`OFL.txt`) for all of them except Permanent Marker, Roboto Slab, Satisfy and Special Elite, which are Apache-2.0 (`LICENSE.txt`). The fonts are bundled unmodified and are not sold on their own.

## AI models (folder `ai/` of the full release zip)
| File | Source | License | Full text |
|---|---|---|---|
| `clip_b32_vision_int8.onnx`, `clip_b32_text_int8.onnx`, `clip_bpe.bin` | OpenAI CLIP ViT-B/32 via [Xenova/clip-vit-base-patch32](https://huggingface.co/Xenova/clip-vit-base-patch32) | MIT | `LICENSES/CLIP-MIT.txt` |
| `aesthetic_b32.bin`, `prompts.bin` | [LAION aesthetic predictor](https://github.com/LAION-AI/aesthetic-predictor) (converted with `tools/convert_head.py`); prompt embeddings made with CLIP (`tools/make_prompts.py`) | MIT | `LICENSES/LAION-aesthetic-predictor-MIT.txt` |
| `mt_th_en_*.onnx`, `mt_vocab.bin` | [Helsinki-NLP/opus-mt-th-en](https://huggingface.co/Helsinki-NLP/opus-mt-th-en) via Xenova | Apache-2.0 | `LICENSES/opus-mt-th-en-Apache-2.0.txt` |
| `upernet_convnext_t_ade_fp16.onnx` | [openmmlab/upernet-convnext-tiny](https://huggingface.co/openmmlab/upernet-convnext-tiny) (UperNet + [ConvNeXt](https://github.com/facebookresearch/ConvNeXt), weights from [MMSegmentation](https://github.com/open-mmlab/mmsegmentation)), exported with `tools/export_upernet.py` + `tools/fp16_onnx.py` | MIT (model card); ConvNeXt MIT; MMSegmentation Apache-2.0 | `LICENSES/ConvNeXt-MIT.txt`, `LICENSES/mmsegmentation-Apache-2.0.txt` |
| `lama_inpaint.onnx` | [LaMa](https://github.com/advimman/lama) via [opencv/inpainting_lama](https://huggingface.co/opencv/inpainting_lama) (prepared with `tools/prepare_lama.py`); magic eraser and highlight recovery | Apache-2.0 | `LICENSES/LaMa-Apache-2.0.txt` |
| `yunet.onnx` | [OpenCV Zoo YuNet](https://github.com/opencv/opencv_zoo/tree/main/models/face_detection_yunet) | MIT | `LICENSES/YuNet-MIT.txt` |

## Notes
- **Region model changed in 1.0.1.** Version 1.0.0 shipped SegFormer-B3, whose NVIDIA Source Code
  License allows research and evaluation use only. It was removed and replaced by UperNet-ConvNeXt-T,
  which covers the same 150 ADE20K classes.
- **Training data.** The region model was trained on ADE20K (MIT Scene Parsing). The model weights are
  published under MIT; the images of the dataset itself carry their own terms and are not distributed here.
- **Visual C++ runtime.** These DLLs are needed by `onnxruntime.dll` on PCs without the
  [Visual C++ Redistributable](https://learn.microsoft.com/cpp/windows/latest-supported-vc-redist).
  Since 1.0.2 they are taken, unmodified, from the redist folder of a licensed Visual Studio 2022 Community
  install (`VC\Redist\MSVC\14.44.35112\x64\Microsoft.VC143.CRT`), which its licence lists as Distributable Code
  that may be shipped app-locally with an application.
- The app's own interface uses fonts already installed with Windows (Segoe UI, Leelawadee UI, Bahnschrift),
  which are not distributed here; the bundled fonts listed above are for text layers. The download website loads Barlow Condensed, IBM Plex Sans Thai and IBM Plex Mono from
  Google Fonts (SIL Open Font License).
- The sample photo on the website is synthetic (drawn by code), not a third-party photo.
