#pragma once
// e39p1_touch 桥接层 — 把参考驱动(hyn_*)的 CST826 触摸数据(rp_buf)喂给固件
// InputManager 的触摸状态机, 使 MappedInputManager::wasScreenTapped() 等
// 既有触摸 API 在 e39p1_touch 上直接生效。仅 ENABLE_E39P1_TOUCH 下编译/链接,
// 其它 env 不引用、不链入, 不受影响。
//
// 设计要点:
//   * 参考驱动是 I2C 当局(自建 ESP-IDF bus1, 引脚见 hyn_cfg.h), 不碰 Arduino Wire。
//   * 驱动在其 ISR 任务里把每次触摸 IRQ 解析进 rp_buf; 本层每帧读 rp_buf 并做
//     跨帧锁存, 防止 e-ink 刷新阻塞 loop 期间漏掉短点。
//   * 驱动 ISR swap_xy=1 把 CST826 raw 对调成 rp_buf.x=竖持纵轴(0..767, 上→下)/y=竖持横轴(0..551, 左→右),
//     正好是 GfxRenderer::tapToLogical Portrait 需要的 phyX/phyY 轴序; BoardConfig 用 swapXY=false、
//     rawMaxX/Y=767/551、flipY=true(Portrait 原点在竖持右上角; 实测校准 2026-11-04, 四角点按)。
#ifdef ENABLE_E39P1_TOUCH
void e39p1TouchInit();  // 初始化 CST826 驱动(建 I2C bus1 + 复位 + 挂 INT 中断 + 起 ISR 轮询任务)
void e39p1TouchPoll();  // 每帧调用: 读 rp_buf 经 latch 喂给 InputManager
#endif
