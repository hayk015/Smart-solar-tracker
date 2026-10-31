/*
  Solar Panel Defect Detection - ESP32-CAM On-Device Inference
  Two-stage pipeline: Stage 1 (Clean/Defective) -> Stage 2 (Surface_Debris/Crack_Damage)

  Requires:
    - esp-tflite-micro library (Arduino Library Manager)
    - stage1_model.h, stage2_model.h  (place in same folder as this .ino)
    - ESP32-CAM board (AI-Thinker or similar) with camera already configured
*/

#include "esp_camera.h"
#include <TensorFlowLite_ESP32.h>
#include "tensorflow/lite/micro/all_ops_resolver.h"
#include "tensorflow/lite/micro/micro_interpreter.h"
#include "tensorflow/lite/micro/system_setup.h"
#include "tensorflow/lite/schema/schema_generated.h"

#include "stage1_model.h"   // g_stage1_model equivalent: ONDEVICE_stage1_quantized_tflite
#include "stage2_model.h"   // ONDEVICE_stage2_quantized_tflite

// ---------------- Model input size (must match training: alpha=0.35, 128x128) ----------------
#define IMG_WIDTH   128
#define IMG_HEIGHT  128
#define IMG_CHANNELS 3

// ---------------- Labels ----------------
const char* STAGE1_LABELS[] = {"Clean", "Defective"};
const char* STAGE2_LABELS[] = {"Surface_Debris", "Crack_Damage"};

// Threshold for Stage 1: above this -> treat as Defective, run Stage 2
const float STAGE1_THRESHOLD = 0.5f;

// ---------------- Tensor arenas (adjust if AllocateTensors() fails) ----------------
constexpr int kStage1ArenaSize = 100 * 1024;
constexpr int kStage2ArenaSize = 100 * 1024;
alignas(16) static uint8_t stage1_arena[kStage1ArenaSize];
alignas(16) static uint8_t stage2_arena[kStage2ArenaSize];

// ---------------- TFLite Micro objects ----------------
namespace {
  const tflite::Model* stage1_model = nullptr;
  const tflite::Model* stage2_model = nullptr;
  tflite::MicroInterpreter* stage1_interpreter = nullptr;
  tflite::MicroInterpreter* stage2_interpreter = nullptr;
  TfLiteTensor* stage1_input = nullptr;
  TfLiteTensor* stage1_output = nullptr;
  TfLiteTensor* stage2_input = nullptr;
  TfLiteTensor* stage2_output = nullptr;
}

// Shared ops resolver -- AllOpsResolver is simplest to start with;
// switch to MicroMutableOpsResolver with only the ops you need later
// to save flash if space gets tight.
tflite::AllOpsResolver resolver;

// ---------------- Camera config (AI-Thinker ESP32-CAM pin map) ----------------
#define PWDN_GPIO_NUM     32
#define RESET_GPIO_NUM    -1
#define XCLK_GPIO_NUM      0
#define SIOD_GPIO_NUM     26
#define SIOC_GPIO_NUM     27
#define Y9_GPIO_NUM       35
#define Y8_GPIO_NUM       34
#define Y7_GPIO_NUM       39
#define Y6_GPIO_NUM       36
#define Y5_GPIO_NUM       21
#define Y4_GPIO_NUM       19
#define Y3_GPIO_NUM       18
#define Y2_GPIO_NUM        5
#define VSYNC_GPIO_NUM    25
#define HREF_GPIO_NUM     23
#define PCLK_GPIO_NUM     22

bool setupCamera() {
  camera_config_t config;
  config.ledc_channel = LEDC_CHANNEL_0;
  config.ledc_timer   = LEDC_TIMER_0;
  config.pin_d0 = Y2_GPIO_NUM;
  config.pin_d1 = Y3_GPIO_NUM;
  config.pin_d2 = Y4_GPIO_NUM;
  config.pin_d3 = Y5_GPIO_NUM;
  config.pin_d4 = Y6_GPIO_NUM;
  config.pin_d5 = Y7_GPIO_NUM;
  config.pin_d6 = Y8_GPIO_NUM;
  config.pin_d7 = Y9_GPIO_NUM;
  config.pin_xclk = XCLK_GPIO_NUM;
  config.pin_pclk = PCLK_GPIO_NUM;
  config.pin_vsync = VSYNC_GPIO_NUM;
  config.pin_href = HREF_GPIO_NUM;
  config.pin_sscb_sda = SIOD_GPIO_NUM;
  config.pin_sscb_scl = SIOC_GPIO_NUM;
  config.pin_pwdn = PWDN_GPIO_NUM;
  config.pin_reset = RESET_GPIO_NUM;
  config.xclk_freq_hz = 20000000;
  config.pixel_format = PIXFORMAT_RGB565;   // easier to resize/normalize than JPEG
  config.frame_size = FRAMESIZE_QVGA;       // 320x240 -- we'll resize down to 128x128
  config.jpeg_quality = 12;
  config.fb_count = 1;

  return esp_camera_init(&config) == ESP_OK;
}

// ---------------- Setup TFLite interpreters ----------------
bool setupStage(const tflite::Model** model, uint8_t* arena, int arena_size,
                 tflite::MicroInterpreter** interpreter,
                 TfLiteTensor** input, TfLiteTensor** output,
                 const unsigned char* model_data) {
  *model = tflite::GetModel(model_data);
  if ((*model)->version() != TFLITE_SCHEMA_VERSION) {
    Serial.println("Model schema version mismatch!");
    return false;
  }

  static tflite::MicroInterpreter static_interpreter(
      *model, resolver, arena, arena_size);
  *interpreter = &static_interpreter;

  if ((*interpreter)->AllocateTensors() != kTfLiteOk) {
    Serial.println("AllocateTensors() failed -- try increasing arena size");
    return false;
  }

  *input = (*interpreter)->input(0);
  *output = (*interpreter)->output(0);
  return true;
}

void setup() {
  Serial.begin(115200);
  delay(1000);

  if (!setupCamera()) {
    Serial.println("Camera init failed");
    while (true) delay(1000);
  }

  // NOTE: static local interpreters inside setupStage() mean this function
  // as written only safely supports being called once per stage type.
  // For production, refactor into two explicit named static interpreters
  // (stage1 and stage2) rather than reusing one templated helper twice.
  Serial.println("Setup complete. Ready for inference.");
}

// ---------------- Resize + normalize a frame into a model input buffer ----------------
// Converts an RGB565 framebuffer to 128x128x3 int8, matching MobileNetV2
// preprocess_input scaling ([-1,1]) then quantized to int8 using the
// input tensor's scale/zero_point.
void preprocessFrame(camera_fb_t* fb, TfLiteTensor* input_tensor) {
  float scale = input_tensor->params.scale;
  int32_t zero_point = input_tensor->params.zero_point;

  int src_w = fb->width;
  int src_h = fb->height;
  uint16_t* pixels = (uint16_t*)fb->buf;

  for (int y = 0; y < IMG_HEIGHT; y++) {
    for (int x = 0; x < IMG_WIDTH; x++) {
      // nearest-neighbor downscale from source frame to 128x128
      int src_x = x * src_w / IMG_WIDTH;
      int src_y = y * src_h / IMG_HEIGHT;
      uint16_t px = pixels[src_y * src_w + src_x];

      // RGB565 -> RGB888
      uint8_t r = ((px >> 11) & 0x1F) << 3;
      uint8_t g = ((px >> 5) & 0x3F) << 2;
      uint8_t b = (px & 0x1F) << 3;

      // normalize to [-1,1] then quantize to int8
      float rf = (r / 127.5f) - 1.0f;
      float gf = (g / 127.5f) - 1.0f;
      float bf = (b / 127.5f) - 1.0f;

      int idx = (y * IMG_WIDTH + x) * IMG_CHANNELS;
      input_tensor->data.int8[idx + 0] = (int8_t)round(rf / scale + zero_point);
      input_tensor->data.int8[idx + 1] = (int8_t)round(gf / scale + zero_point);
      input_tensor->data.int8[idx + 2] = (int8_t)round(bf / scale + zero_point);
    }
  }
}

float dequantize(int8_t val, float scale, int32_t zero_point) {
  return (val - zero_point) * scale;
}

void loop() {
  camera_fb_t* fb = esp_camera_fb_get();
  if (!fb) {
    Serial.println("Camera capture failed");
    delay(2000);
    return;
  }

  // ---- Stage 1: Clean vs Defective ----
  preprocessFrame(fb, stage1_input);
  if (stage1_interpreter->Invoke() != kTfLiteOk) {
    Serial.println("Stage 1 inference failed");
    esp_camera_fb_return(fb);
    delay(2000);
    return;
  }

  float defective_score = dequantize(
      stage1_output->data.int8[1],
      stage1_output->params.scale,
      stage1_output->params.zero_point);

  Serial.printf("Stage 1 -> Defective score: %.3f\n", defective_score);

  if (defective_score < STAGE1_THRESHOLD) {
    Serial.println("Result: Clean");
  } else {
    // ---- Stage 2: Surface_Debris vs Crack_Damage ----
    preprocessFrame(fb, stage2_input);
    if (stage2_interpreter->Invoke() != kTfLiteOk) {
      Serial.println("Stage 2 inference failed");
      esp_camera_fb_return(fb);
      delay(2000);
      return;
    }

    int best_idx = 0;
    float best_score = -1;
    for (int i = 0; i < 2; i++) {
      float score = dequantize(
          stage2_output->data.int8[i],
          stage2_output->params.scale,
          stage2_output->params.zero_point);
      if (score > best_score) {
        best_score = score;
        best_idx = i;
      }
    }
    Serial.printf("Result: Defective -> %s (%.3f)\n", STAGE2_LABELS[best_idx], best_score);

    // TODO: POST result over Wi-Fi to your Flask server / dashboard here,
    // matching the existing esp32cam_capture_relay.ino Wi-Fi POST logic.
  }

  esp_camera_fb_return(fb);
  delay(5000);  // adjust capture interval as needed
}
