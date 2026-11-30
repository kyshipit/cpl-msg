/**
 * tinyml
 * 纯 C 的 int8 量化 MLP 推理引擎（零第三方依赖，可直接搬到 MCU/RTOS）。
 * 网络：in(64) -> dense(24, relu) -> dense(7, softmax)
 * 权重由训练脚本导出到 ai/model_intent_int8.h。
 *
 * 量化方式：权重与激活都是 int8，累加用 int32，层间按 float scale 反量化再重新量化
 * （等价于 TFLite 的 requantize，只是这里用 float 乘 scale 表达，便于阅读与移植；
 *  在纯 MCU 目标上可把 `acc * scale` 换成 (acc * multiplier) >> shift 的定点形式）。
 */
#ifndef AI_TINYML_H
#define AI_TINYML_H

#include <stdint.h>
#include "ai/embed.h"
#include "ai/model_intent_int8.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    int      cls;                          /* argmax 类别下标 */
    float    prob[TML_NUM_CLASS];          /* softmax 概率 */
    float    top_prob;                     /* 最大概率，低于阈值应降级到规则/检索 */
} TmlResult;

/* 用已归一化的浮点特征推理 */
void tinyml_run(const float x[EMB_DIM], TmlResult *out);

/* 一步到位：原始文本 -> 意图。infer 线程池里调的就是这个 */
void tinyml_classify_text(const char *text, uint32_t len, TmlResult *out);

const char *tinyml_class_name(int cls);

/* 模型静态内存占用（字节），用于容量规划与文档核对 */
uint32_t tinyml_model_bytes(void);

/* 单条推理的近似整数乘加次数 */
uint32_t tinyml_macs(void);

#ifdef __cplusplus
}
#endif
#endif
