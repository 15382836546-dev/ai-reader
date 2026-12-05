#include "UC8279Driver.h"

#include <Arduino.h>  // Serial (mirror debug log)
#include <BoardConfig.h>
#include <esp_task_wdt.h>  // [2026-10-22 LUTEXP] esp_task_wdt_reset: 实验套件阻塞 loopTask 期间喂狗(12:31 实测 55s 阻塞触发 TWDT abort 重启)

namespace freeink {
namespace {



// GC — Global Clear: strong waveform, used for the first / full clean paint.
static const uint8_t LUT_GC[] = {
  
    0x01, 0x18, 0x04, 0x0E, 0x0A, 0x01, 0x01,
    0x01, 0x0A, 0x00, 0x00, 0x00, 0x01, 0x01,
    0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    /*WW*/
    0x01, 0x58, 0x04, 0x8E, 0x8A, 0x01, 0x01,
    0x01, 0x0A, 0x00, 0x00, 0x00, 0x01, 0x01,
    0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    /*BW*/
    0x01, 0x18, 0x04, 0x8E, 0x8A, 0x01, 0x01,
    0x01, 0x0A, 0x00, 0x00, 0x00, 0x01, 0x01,
    0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    /*WB*/
    0x01, 0x18, 0x04, 0x4E, 0x0A, 0x01, 0x01,
    0x01, 0x4A, 0x00, 0x00, 0x00, 0x01, 0x01,
    0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    /*BB*/
    0x01, 0x98, 0x04, 0x4E, 0x0A, 0x01, 0x01,
    0x01, 0x4A, 0x00, 0x00, 0x00, 0x01, 0x01,
    0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
};

// [2026-11-06 深度清屏 v3] LUT_GC_DEEP —— 单遍 GC 清不动累积残影的增强表。
//   v1 教训(用户实测): WW B3 单相位白驱 46 帧导致"刷完干净、撤场 200-300ms 后满屏噪点"
//   —— 厂商全表单相位上限 24 帧不是巧合, 超长同极性驱动致粒子过冲/电荷失衡, 撤场后漂移;
//   且 WW 白驱 56 vs WB/BB 黑驱 24 的整屏极性功失衡加剧漂移。
//   v2 改法: ① 加帧拆散到多个 ≤14 帧相位(全表不出现 >24 帧单相位);
//            ② WW/BW(白恢复)与 WB(黑驱)对称加深到 58 帧总功, 极性功平衡。
//   v2 烧录结论(用户实测): 1190ms 确认生效但仍撤场噪点; "白刷→静置→黑刷"双遍也仍噪 →
//   波形恢复功与两遍驱动均排除, 噪点 = 0x02 撤场瞬间"急刹车"。
//   v3 改法(软着陆): 每组 row1 末尾 B4 追加 0x1E(极性 00 不驱 + 30 帧 ≈ 386ms) —— LUT 收尾前
//   电极仍被主动扫描保持(VCOM), 粒子在受控零场中机械停稳, 之后才走 0x02 断泵。极性 00+帧数
//   组合已被 LUT_SOFT v2.1 大量实证(0x02=不驱 2 帧 padding)。组总帧 WW 86→116 →
//   T ≈ 83 + 116×12.86 ≈ 1575ms。若 v3 仍噪 → 软着陆假设也证伪, 回退 = 表内数值改回 GC 原值。
//   与 LUT_GC 差异 = WW/BW/WB 三组 row1: B1 0x0A(停10)→0x8A/0x8A/0x8E(白) 或 0x4A/0x4A/0x4E(黑),
//   B2 0x00→0x8A/0x4A, B3 0x00→0x8E/0x4E。极性位全部厂商语义原值, 仅复用已实证的帧数字段。
//   组总帧 62→~87 → T ≈ 83ms + 87×12.86ms ≈ 1200ms(比普通 GC 慢 ~320ms)。
//   若 v2 仍噪点 → 说明该面板不接受 >24 帧总恢复, 回退 = 表内数值全改回 GC 原值(钩子保留)。
static const uint8_t LUT_GC_DEEP[] = {

    0x01, 0x18, 0x04, 0x0E, 0x0A, 0x01, 0x01,
    0x01, 0x0A, 0x00, 0x00, 0x1E, 0x01, 0x01,
    0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    /*WW —— row1 停10→白10+白10+白14, 白总功 24→58, 单相位 ≤24*/
    0x01, 0x58, 0x04, 0x8E, 0x8A, 0x01, 0x01,
    0x01, 0x8A, 0x8A, 0x8E, 0x1E, 0x01, 0x01,
    0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    /*BW(黑→白, 残影文字翻白的专用组) —— 同 WW 加深: 白总功 24→58*/
    0x01, 0x18, 0x04, 0x8E, 0x8A, 0x01, 0x01,
    0x01, 0x8A, 0x8A, 0x8E, 0x1E, 0x01, 0x01,
    0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    /*WB(白→黑, 新画文字) —— 对称加深黑驱: 黑总功 24→58*/
    0x01, 0x18, 0x04, 0x4E, 0x0A, 0x01, 0x01,
    0x01, 0x4A, 0x4A, 0x4E, 0x1E, 0x01, 0x01,
    0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    /*BB —— 与 GC 原值相同(白基准全清时不执行)*/
    0x01, 0x98, 0x04, 0x4E, 0x0A, 0x01, 0x01,
    0x01, 0x4A, 0x00, 0x00, 0x00, 0x01, 0x01,
    0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
};

// DU — Differential Update: fast page turn, some ghosting (matches e39p1 refresh()).
static const uint8_t LUT_DU[] = {
    /*Vcom*/
    0x01, 0x06, 0x01, 0x06, 0x06, 0x01, 0x01,
    0x01, 0x04, 0x01, 0x01, 0x00, 0x01, 0x01,
    0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    /*WW*/
    0x01, 0x06, 0x81, 0x06, 0x06, 0x01, 0x01,
    0x01, 0x04, 0x01, 0x01, 0x00, 0x01, 0x01,
    0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    /*BW*/
    0x01, 0x86, 0x81, 0x86, 0x86, 0x01, 0x01,
    0x01, 0x84, 0x81, 0x01, 0x00, 0x01, 0x01,
    0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    /*WB*/
    0x01, 0x46, 0x41, 0x46, 0x46, 0x01, 0x01,
    0x01, 0x44, 0x41, 0x01, 0x00, 0x01, 0x01,
    0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    /*BB*/
    0x01, 0x06, 0x01, 0x06, 0x06, 0x01, 0x01,
    0x01, 0x04, 0x01, 0x41, 0x00, 0x01, 0x01,
    0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
};

// [2026-11-28 回退] DU 软着陆(LUT_DU[_BLACKBASE]_SOFTLAND)已撤回: land14/land30 两版 padding
//   真机实测均治不了残影, 每帧 DU 白烧 ~390ms 导致首页导航/翻页严重不跟手(2026-11-28
//   16:21 log 实锤: 每键 802ms, 其中 390ms 是 padding 干等)。表/选择分支/模式名后缀一并
//   删除, DU 恢复原表(翻页 ~410ms)。

// [2026-11-09 黑基浅字修复] LUT_DU_BLACKBASE —— 黑基准差分模式专用 DU 表。与 LUT_DU 的
//   差异 = BB 组(2026-11-09 浅字修复) + BW 组(2026-11-28 路线A 白驱 24→32f, 见表内注释)。
//   [2026-11-28 回退] DC平衡收敛拍(BW 黑拍/白尾 + BB 白拍)真机实测屏幕闪烁严重, 已整体
//   撤回, 本表恢复仅 BB 组差异原状。单向白驱的 DC 失衡问题另寻出路(见 GPIO12 断电轨讨论)。
//   为何要改: 黑基模式下台账(0x10)恒黑, "新帧要黑"的像素全部走 BB 组对比,
//   到深灰 → 新字偏浅(2026-11-09 传书页 Connecting→Connected 实机, 台账有效状态下的原生
//   波形弱点; EPUB 因文字重叠密度高 + 周期 GC 掩盖不明显)。修复: BB 黑驱 1→14 帧。
//   [帧预算] 帧周期 12.86ms, 总时长 T = 83ms + 12.86ms × max(被执行组总帧数)。黑基白底
//   场景执行组 = Vcom(26f) + BW(24f) + BB: 原 BB 25f; 新 BB row0 不驱 padding 19→7 帧
//   (0x06→0x02, 极性 00 不变) + row1 B1 0x04→0x02(2f)、B3 0x41→0x4E(黑驱 1→14 帧,
//   极性 01 = 厂商 BB 原值不动)、B4 保持 0x00(EXP#8: 0 帧仍执行 ~1f) → 新 BB 总帧
//   7+2+1+14+1 = 25f ≤ 26f → 【总时长不变, 仍 ~410ms】。14 帧黑驱 = GC BB 组的黑驱段
//   同款帧数(0x4E), GC 从白拉饱和黑就是这 14 帧完成的 → 实证档位。
//   [影响面隔离] 仅 _skipOldRamWrite(黑基模式)时选用(见 display() 的 lut 选择); 常规 DU
//   (TXT 阅读器等)仍用 LUT_DU, 零回归。static const = rodata, DRAM 零新增。
//   [铁律合规] 仅动 bits5-0 帧数字段; 极性位(bit7-6)全部保持厂商 DU 表原值。
//   [2026-11-10 编译开关] 仅定义 FLASH_SOFT_DU 时编入; 未定义时本表与 display() 的选择
//   分支一并剔除, 二进制回到黑基接入前形态(_skipOldRamWrite 恒 false, 恒走 LUT_DU)。
#ifdef FLASH_SOFT_DU
static const uint8_t LUT_DU_BLACKBASE[] = {
    /*Vcom —— 与 LUT_DU 逐字节相同*/
    0x01, 0x06, 0x01, 0x06, 0x06, 0x01, 0x01,
    0x01, 0x04, 0x01, 0x01, 0x00, 0x01, 0x01,
    0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    /*WW —— 与 LUT_DU 逐字节相同(黑基下台账恒黑, WW 组实际不执行)*/
    0x01, 0x06, 0x81, 0x06, 0x06, 0x01, 0x01,
    0x01, 0x04, 0x01, 0x01, 0x00, 0x01, 0x01,
    0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    /*BW —— [2026-11-28 路线A·白驱加帧] row1 B3 空槽 0x01→0x88(白驱 1→8 帧): 白驱总数
      24→32 帧, 把欠饱和悬空粒子推到胶囊顶墙钉死(墙位约束 >> 陷驻电荷释放场), 治静置期
      "没推满就撤场 → 粒子慢慢回漂 → 旧页轮廓浮现"。白驱是"继续推", 与已撤回的 land30
      空拍(原地冻结, 位置仍不稳定)本质不同。
      [历史] 同日早些的 DC平衡收敛拍(B3 0x42黑拍/B4 0x82白尾)因全屏暗脉冲闪烁严重已撤回。
      [判别预期] 净电荷同步增大(每帧多 8f 单向白驱), 若真机静置残影反而恶化 = 陷驻电荷
      成分占主导、欠饱和假设证伪。
      [帧预算] 组驱动帧 24→32f, 超过 Vcom 26f 预算 → 总时长 410→~494ms(+77ms)。
      [影响面] 仅本表(黑基模式); LUT_DU 原表不动, TXT 普通差分零回归。*/
    0x01, 0x86, 0x81, 0x86, 0x86, 0x01, 0x01,
    0x01, 0x84, 0x81, 0x88, 0x00, 0x01, 0x01,
    0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    /*WB —— 与 LUT_DU 逐字节相同(黑基下台账恒黑, WB 组实际不执行)*/
    0x01, 0x46, 0x41, 0x46, 0x46, 0x01, 0x01,
    0x01, 0x44, 0x41, 0x01, 0x00, 0x01, 0x01,
    0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    /*BB —— [2026-11-09 浅字修复] row0 padding 19→7 帧, row1 B3 黑驱 1→14 帧(0x4E)。
      [2026-11-28 回退] DC平衡白拍(B1 0x02→0x82)随 BW 收敛拍一并撤回, 恢复空拍原值。*/
    0x01, 0x02, 0x01, 0x02, 0x02, 0x01, 0x01,
    0x01, 0x02, 0x01, 0x4E, 0x00, 0x01, 0x01,
    0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
};

// [2026-12-01 稀疏页自适应·W40] LUT_DU_BLACKBASE_W40 —— 与 LUT_DU_BLACKBASE 唯一差异 =
//   BW row1 B3 0x88→0x90(白驱 8→16 帧), BW 组白驱总数 32→40 帧。
//   为何要加: 黑基下台账恒黑, 白底占比 >90% 的稀疏页(两三行字/章节尾/首页)每帧几乎全屏
//   单向推白, 电压轨负载最重 → 欠驱"没推到贴墙"的粒子最多 → 白底上黑点噪点几乎必现
//   (2026-12-01 用户真机观察)。本表给稀疏页多 8 帧推白余量, 专攻"工人忙不过来"层。
//   [两档对照判别] 与 w32 组成 32f/40f 两点曲线: 稀疏页噪点随白驱帧数增加而减轻 =
//   欠饱和主导, 可继续加帧/静置补推; 反而加重 = DC 失衡(门框歪)主导, 转向 VCOM 层。
//   [代价] BW 40f 成总时长新瓶颈 → 稀疏页刷新 410→~597ms(+187ms vs 原表); 仅稀疏页生效,
//   密页/翻页主路径仍 w32(~494ms)。触发条件见 display() 的 sparsePage 判定(白色占比>90%)。
//   [影响面] 仅 _skipOldRamWrite 且稀疏页; LUT_DU/LUT_DU_BLACKBASE 不动。static const =
//   rodata 245B, 堆零新增; 密度统计为 render 任务内 48KB popcount 扫描(~1-2ms, 不碰堆)。
static const uint8_t LUT_DU_BLACKBASE_W40[] = {
    /*Vcom/WW/WB —— 与 LUT_DU_BLACKBASE 逐字节相同*/
    0x01, 0x06, 0x01, 0x06, 0x06, 0x01, 0x01,
    0x01, 0x04, 0x01, 0x01, 0x00, 0x01, 0x01,
    0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x01, 0x06, 0x81, 0x06, 0x06, 0x01, 0x01,
    0x01, 0x04, 0x01, 0x01, 0x00, 0x01, 0x01,
    0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    /*BW —— 唯一改动: row1 B3 0x88→0x90(白驱 8→16 帧), 白驱 19+4+1+16 = 40 帧*/
    0x01, 0x86, 0x81, 0x86, 0x86, 0x01, 0x01,
    0x01, 0x84, 0x81, 0x90, 0x00, 0x01, 0x01,
    0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x01, 0x46, 0x41, 0x46, 0x46, 0x01, 0x01,
    0x01, 0x44, 0x41, 0x01, 0x00, 0x01, 0x01,
    0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    /*BB —— BB14 浅字修复原样保留*/
    0x01, 0x02, 0x01, 0x02, 0x02, 0x01, 0x01,
    0x01, 0x02, 0x01, 0x4E, 0x00, 0x01, 0x01,
    0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
};
#endif  // FLASH_SOFT_DU

// [2026-11-28 回退] 见上方 DU 软着陆回退注释 —— LUT_DU_BLACKBASE_SOFTLAND 一并删除,
//   黑基差分恢复原 LUT_DU_BLACKBASE(BB 组 0x4E 黑驱14帧 + 浅字修复原样保留)。

// [2026-10-22 白刷 v2(final) — v3 柔和调优已回退] UC8279(NZ12) 行格式(7 字节/行):
//   [0x01 行标志, B1, B2, B3, B4, 0x01, 0x01] —— B1..B4 疑为 datasheet"4 子相位"的
//   逐字节电平(每字节 bit7-6 = 该子相位极性: 10=VDL=白驱 / 01=VDH=黑驱 / 00=VCOM=不驱)。
//   已实证为极性字节的: B1(GC WW 0x58 黑kick→0x18 不驱 = v2 白刷, 真机验证)、
//   B3(0x8E 白驱→0x0E 不驱 = 全黑事故指纹)、B4(v3 误当"白驱帧数"改 0x8A→0x5A, 真机实测
//   刷屏时长不变 1083ms + 末态全黑 → B4=极性字节, 0x5A 的 01=黑驱成了末驱)。
//   B2 疑同为极性(DU 表: BW 组 0x81=白驱 / WB 组 0x41=黑驱, 与 DU 语义吻合)。
//   ★ [2026-10-22 v2.1 已写入生产表] 帧字段/地板模型四轮实证闭环(LUTEXP 25 项数据,
//   详见套件头注释): B1..B4 = bit7-6 极性 + bits5-0 帧数(帧周期 12.86ms),
//   T = 83ms + 12.86ms × max(所有被执行组总帧数), 单组砍帧会被其余组 62 帧地板 mask。
//   柔和 v2.1 = 全组砍 padding: 各组 row0 B1 帧数 24→2(BB 组白 kick 0x98→0x82 极性
//   保持), 共 5 字节差, 每组 62→40 帧 → 预期白刷 880→~597ms。白驱相位(B3/B4)与
//   极性位全部厂商原值。若真机异常, 回退 = v2 单字节差(B1 0x58→0x18, 已验证)。
//   [2026-10-08 v2.2] 用户报白刷后发暗 + 黑点噪点 → 根因即 v2.1 砍掉 WW 黑kick 致 seat 不足; 已恢复
//   WW B1 0x02→0x58(仅 WW 组, 其余组维持 v2.1 padding), 白清主导组回到 62 帧, 白刷 ~880ms 但能彻底刷白。
//   [2026-10-27 v2.4] v2.3 的 kick04(黑驱4帧)用户仍判"还是黑闪/黑闪闪得快", 要真·白闪 →
//   WW B1 0x44→0x02(不驱, 直接进白驱相位) 回到 v2 白刷配置。风险: 缺黑 seat 预脉冲, 多次翻页
//   可能重现 v2.1 型发暗/黑点; 届时改白色预脉冲(0x8x 首相位)另开 LUTEXP。白刷 ~620ms。
//   [2026-10-27 v2.5] 用户要白闪"更不显眼" → 白驱相位 B3/B4: 0x8E/0x8A → 0x8A/0x88(白驱 24→18
//   帧, 白脉冲更短)。整组 40 帧不变, 总时长仍 ~600ms。发暗风险同 v2.4, 验证后定。
//   证据链: UC8179c datasheet p22 电平编码 + bitbank2 bb_epaper wiki + GC/DU 五组交叉验证。
//   兜底: 开机清屏/菜单 Full/Half 仍走 LUT_GC 厂商强清, 系统级残影有周期性重饱和。
//   [2026-11-07 当前态: 40 帧] 用户经 v2.9(40)→v2.10(62)→改回 40 帧 多轮实证, 最终选定 40 帧/组:
//   全组不驱 padding 24→2(Vcom/WW/BW/WB B1 0x18→0x02、BB 0x98→0x82 极性 10 保持), 白驱功 24 帧
//   不变, ~600ms。回退 = 62 帧(0x18/0x98)。
static const uint8_t LUT_SOFT[] = {
    /*Vcom —— [40 帧] B1 0x18→0x02 (不驱 padding 24→2 帧, 组 62→40 帧)*/
    0x01, 0x02, 0x04, 0x0E, 0x0A, 0x01, 0x01,
    0x01, 0x0A, 0x00, 0x00, 0x00, 0x01, 0x01,
    0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    /*WW —— v2.4 [2026-10-27 用户判读修正]: B1 0x44(黑驱4帧)→0x02(不驱2帧), 回到 v2 白闪配置。
       第五轮 LUTEXP 扫 kick20/16/08/04 用户均判"还是黑闪/黑闪闪得快" —— 之前错在只减黑kick
       帧数、极性始终是黑色(01), 底色根本没变。真·白闪 = 白→白像素不先被驱黑, 直接进白驱相位
       (B3 0x8E/B4 0x8A) → 整屏以白为主闪。
       ★ [2026-10-27 v2.5] 用户认可 v2.4 白度, 但要求白闪"调低一点、没那么明显" —— 将白驱相位
       B3 0x8E(白驱14帧)→0x8A(白驱10帧)、B4 0x8A(白驱10帧)→0x88(白驱8帧), 白驱总帧数
       24→18(约 -31%), 白脉冲更短、闪得不那么扎眼。白刷整组 40 帧不变(其余组 40 帧地板 mask,
       总时长仍 ~600ms), 仅白驱相位时长收缩。风险: 缺黑色 seat 预脉冲 + 白驱再缩短, 多次翻页
       可能重现 v2.1 型发暗/黑点; 若真机验证发暗, 优先回调 B3/B4 至 0x8E/0x8A(即回退 v2.5),
       或改【白色预脉冲】(B1 0x8_ 极性首相位)另开一轮 LUTEXP。
       ★ [2026-11-06 v2.8] 用户指令"白刷帧数调到 62" —— 全组帧数拉回 GC 地板(每组 62 帧),
       验证"62 帧行程是否消除白刷噪点"。改法 = v2.1 的【反向回退】+ 一处白驱还原:
         Vcom/BW/WB row0 B1 0x02→0x18 (不驱 padding 2→24 帧, 极性 00 不变);
         BB row0 B1 0x82→0x98 (白 kick 2→24 帧, 极性 10 不变, 白清屏不执行);
         WW row0: B1 0x02→0x18 (不驱 padding —— 注意【不是】0x58 黑 kick, 保持真白闪),
                  B3 0x8A→0x8E、B4 0x88→0x8A (白驱 10+8=18 帧 → GC 原值 14+10=24 帧)。
       与 LUT_GC 的差异收窄到【仅 1 字节】: WW row0 B1 0x58(黑 kick) vs 0x18(不驱)。
       预期: 时长回到 ~880ms(与 GC 同档); 白驱总功回到 24 帧。
       判读(2026-11-07 当前态): 40 帧/组, 白驱功 24 帧(B3 0x8E/B4 0x8A 厂商上限),
       padding 2 帧(B1 0x02), ~600ms。回退 = 62 帧(0x18)。*/
    0x01, 0x02, 0x04, 0x8E, 0x8A, 0x01, 0x01,
    0x01, 0x0A, 0x00, 0x00, 0x00, 0x01, 0x01,
    0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    /*BW —— [40 帧] B1 0x18→0x02 (不驱 padding 24→2 帧, 组 62→40 帧)*/
    0x01, 0x02, 0x04, 0x8E, 0x8A, 0x01, 0x01,
    0x01, 0x0A, 0x00, 0x00, 0x00, 0x01, 0x01,
    0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    /*WB —— [40 帧] B1 0x18→0x02 (不驱 padding 24→2 帧, 组 62→40 帧)*/
    0x01, 0x02, 0x04, 0x4E, 0x0A, 0x01, 0x01,
    0x01, 0x4A, 0x00, 0x00, 0x00, 0x01, 0x01,
    0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    /*BB —— [40 帧] B1 0x98→0x82 (白 kick 24→2 帧, 极性 10 保持; 白清屏时不执行)*/
    0x01, 0x82, 0x04, 0x4E, 0x0A, 0x01, 0x01,
    0x01, 0x4A, 0x00, 0x00, 0x00, 0x01, 0x01,
    0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
};

constexpr int UC8279_LUT_GROUP = 49;  // bytes per 0x20..0x24 LUT register

// [2026-11-26 回退] 2026-11-20 方案1(0x02 关泵前 150ms 静置, kPowerOffSettleMs +
//   EPD_SETTLE_BEFORE_POWEROFF_DISABLE 开关)已整体撤回: 用户实测满电闲置残影浮现加重,
//   怀疑撤场前静置窗口改变撤场起点状态; 两处调用点与常量已删, 见 deepSleep()/enterWarm()
//   同日注释。撤场急刹车的原始归因记录(LUT_GC_DEEP v1-v2 实证"撤场噪点=0x02 急刹车")
//   仍有效, 满电闲置残影的现行主嫌疑 = warm park 长期静置电容泄放(见 docs/
//   low-battery-ghosting-analysis.md 状态区)。

// [2026-11-28 回退] 2026-11-20 方案3(低电 PLL 放慢)已整体撤回: 用户实测该方案上线后
//   黑影出现更频繁, 怀疑慢档 PLL 改变帧周期/驱动节奏反而加剧欠驱动残影。常量(kPllNormal
//   及四条探测基线)、setSlowPll 门控、sendConfig 与两处 warm 分支的 0x30 档位写、
//   display() 尾部的方向自检 probe 块、displayCustomLutFull 的 LUTEXP 保存/恢复均已删,
//   0x30 恢复恒写厂商原值 0x0F, 行为回到 2026-11-20 之前。

// [2026-10-22 LUTEXP] 波形实验矩阵定义(仅供 runLutExperimentSuite, 串口 CMD:LUTEXP 触发)。
//   背景: 白刷(LUT_SOFT)初版手改字节实测整屏驱黑, 本表用【单变量法】逐项实证波形语义。
//   [2026-10-22 解码完成] 行格式已由 datasheet + GC/DU 交叉验证 + 全黑指纹三重确认
//   (见 LUT_SOFT 定义处注释), EXP#1 即新 LUT_SOFT 的单字节补丁, 本套件保留作回归证据。
//   每项只改 WW 组的一个变量(单字节改值 / 整组替换), 其余字节与 LUT_GC 逐字节一致。
//   分组寄存器: 0x20=Vcom(组0) 0x21=WW(组1) 0x22=BW(组2) 0x23=WB(组3) 0x24=BB(组4)。
//   [2026-10-22 第二轮 EXP#8-#14: 帧字段定位 — ★已破解] 真机 log 五点拟合:
//   B1..B4 每字节 = bit7-6 极性 + bits5-0 帧数, 帧周期 12.86ms(≈78Hz, ≈552 行扫描),
//   总时长 T ≈ 83ms 固定开销 + 12.86ms × 被执行组最大帧数(#7 证: 其余组保留 GC 时不缩短)。
//   证据: #9(B2 4→60帧 +720ms)/#13(B1 24→56帧 +410ms)/#14(B3 14→62帧 +620ms) 三点独立
//   拟合 12.81/12.86/12.92ms 误差<1%; #1/#2/#3 只动极性时长全不变(极性零时长影响)。
//   B5/B6 = 加法扩展字段: 额外帧 = (V-1)×28 / (V-1)×24, 0 与 1 均无效果(#8/#11 证
//   bits5-0=0 会被当 ≥1 帧)。28/24 帧单位含义未解, 与生产无关。
//   [2026-10-22 第三轮 EXP#15-#21 + 第四轮模型修正] 砍帧不缩时长(#15-#19 全 880ms),
//   加帧精确跟踪(#20/#21 = 1240/1190ms) → 总时长由【所有被执行组的最大帧数】决定
//   (T = 83ms + 12.86ms × max), 单组砍帧被其余组 62 帧地板 mask。LUTEXP 管线旧RAM
//   全白 → 被执行组 = Vcom+WW+WB。第四轮 #22-#24 用 groupMask 多组砍 padding 验证
//   地板模型并预演生产候选(柔和 v2.1 = 全组 B1 24帧→2帧, 预期 880→597ms)。
struct LutExpDef {
  const char* label;   // 实验标签(串口打印, 与照片对应)
  int srcTable;        // 整组替换的源表: 0=LUT_GC 1=LUT_DU
  int srcGroup;        // -1=保留 GC 的 WW 组只打字节补丁; 0..4=用 srcTable 的该组整组替换 WW 组
  uint8_t groupMask;   // [第四轮新增] 字节补丁的目标组位掩码: bit0=Vcom(0x20) bit1=WW(0x21)
                       //   bit2=BW(0x22) bit3=WB(0x23) bit4=BB(0x24); 0 = 仅 WW(旧行为)。
                       //   各组行结构相同(7B/行), 同一偏移在所有组语义对齐(都是 row0 B1..B4)。
  int patchCount;      // 字节补丁个数(仅 srcGroup==-1 时生效)
  struct { uint8_t off; uint8_t val; } patches[3];  // off: 组内偏移(0..48), val: 改成的新值; 最多 3 个补丁(白驱扫描需同时改 B1/B3/B4)
};

// GC 各组 row0 相位对照([2026-10-22 解码修正] 行格式=[01 标志, L0, F0, L1, F1, 01, 01],
// 电平 L 高 2 位: 10=白驱/01=黑驱/00=不驱; 读表用, 勿改):
//   Vcom row0=[01 18 04 0E 0A 01 01] = 不驱4帧 + 不驱10帧
//   WW   row0=[01 58 04 8E 8A 01 01] = 黑kick 4帧 + 白驱138帧 ← 全清黑闪来源
//   BW   row0=[01 18 04 8E 8A 01 01] = 不驱4帧 + 白驱138帧 (黑→白)
//   WB   row0=[01 18 04 4E 0A 01 01] = 不驱4帧 + 黑驱10帧 (白→黑)
//   BB   row0=[01 98 04 4E 0A 01 01] = 白kick 4帧 + 黑驱10帧 (黑→黑)
//   DU WW row0=[01 06 81 06 06 01 01] = 不驱129帧 + 不驱6帧 (翻页背景不动, 不闪)
const LutExpDef kLutExperiments[] = {
    // [2026-10-22 套件精简] 四轮 25 项实证已完成(极性/帧数/地板模型全部闭环, 见套件头
    //   注释与 LUT_SOFT 注释), 历史实验矩阵撤出代码、证据存档于工作记忆。仅保留 3 项:
    // #0 基线对照: 原版 GC(62 帧 = 880ms 地板), 校准观察基准
    {"gc-baseline (no patch)",              0, -1, 0,    0, {}},
    // #1 [柔和 v2.1 候选预演·上半] Vcom+WW+BW+WB(mask 0b01111) 砍 padding:
    //   各组 row0 B1 帧数 24→2(62→40 帧) → 预期 ~597ms
    {"v21-grps0123-pad02",                  0, -1, 0x0F, 1, {{1, 0x02}, {0, 0}}},
    // #2 [柔和 v2.1 候选预演·下半] BB 组白 kick 24帧→2帧(极性 10 保持; 白清屏不执行)
    {"v21-bb-whitekick02",                  0, -1, 0x10, 1, {{1, 0x82}, {0, 0}}},
    // [2026-10-27 第五轮] SOFT 黑kick 帧数扫描: LUT_SOFT WW 组 row0 B1=0x58 = 黑驱24帧
    //   (~308ms), 即阅读页白刷"黑一下"的直接来源; v2.1 砍成不驱(0x02)又致 seat 不足
    //   (白刷后发暗+黑点)。两个端点都试过, 中间值从未扫过 —— 本组单变量扫黑kick 帧数
    //   (极性 01 黑驱保持, 只动 bits5-0), 找"白刷够白 且 黑闪不扎眼"的最小帧数:
    //   0x54=20帧 0x50=16帧 0x48=8帧 0x44=4帧(帧周期 12.86ms)。
    //   观察判读: ①黑闪的深浅/时长是否可接受 ②5s 观察窗终态白度(发暗?黑点噪点?)。
    //   注意: 套件基底是 LUT_GC(其余组 62 帧地板 mask), 单项总时长仍 ~880ms; 生产
    //   LUT_SOFT 其余组 40 帧, 同值落地后总时长更短 —— 但 WW 组逐字节与实验一致,
    //   黑闪观感/终态白度可直接对照选值。
    {"soft-ww-kick20",                      0, -1, 0,    1, {{1, 0x54}, {0, 0}}},
    {"soft-ww-kick16",                      0, -1, 0,    1, {{1, 0x50}, {0, 0}}},
    {"soft-ww-kick08",                      0, -1, 0,    1, {{1, 0x48}, {0, 0}}},
    {"soft-ww-kick04",                      0, -1, 0,    1, {{1, 0x44}, {0, 0}}},
    //   [结果 2026-10-27] 第五轮 kick20/16/08/04 用户均判"仍是黑闪"(极性始终黑色), 故不落 kick
    //   系列; 改回 v2 白闪配置(WW B1=0x02 不驱, = v2.4)。本组 4 项保留作实验证据, 不作生产选值。
    // [2026-10-27 第六轮] 白驱(B3/B4)单变量扫描 —— 本次目标: 让白闪的白≈页面背景白(过冲最小、闪最柔)。
    //   套件基底 LUT_GC 的 WW 组 row0 = [01 58 04 8E 8A 01 01]; 本组固定 B1=0x02(不驱, 与生产 v2.5 一致,
    //   去掉黑 kick 避免混入黑闪误导观感)、B2=0x04(不驱4帧, 同 GC 基底/生产), 仅单变量扫 B3/B4(白驱帧数)。
    //   极性 bit7-6=10(白驱)保持; 帧数 = bits5-0(帧周期 12.86ms)。候选自 v2.5 的 18 帧向下扫:
    //   wd-ref18 = v2.5 生产参照(0x8A/0x88 = 10+8 帧); wd-14(0x88/0x86 = 8+6); wd-10(0x86/0x84 = 6+4);
    //   wd-06(0x84/0x82 = 4+2); wd-03(0x82/0x80 = 2+≥1, 0x80 bits5-0=0 按地板模型当≥1帧)。
    //   判读: ① 白闪亮度 vs 背景白(想要贴近) ② 终态白度是否干净(白驱过低→整页发灰/黑点) ③ 重影需落地后真机连翻实测。
    //   注意: 套件基底 GC 其余组 62 帧地板 mask, 单项总时长仍 ~880ms; 生产 LUT_SOFT 其余组 40 帧, 同值落地后总时长更短。
    {"wd-ref18 (v2.5 white-drive 18f)",     0, -1, 0,    3, {{1, 0x02}, {3, 0x8A}, {4, 0x88}}},
    {"wd-14 (white-drive 14f)",             0, -1, 0,    3, {{1, 0x02}, {3, 0x88}, {4, 0x86}}},
    {"wd-10 (white-drive 10f)",             0, -1, 0,    3, {{1, 0x02}, {3, 0x86}, {4, 0x84}}},
    {"wd-06 (white-drive 6f)",              0, -1, 0,    3, {{1, 0x02}, {3, 0x84}, {4, 0x82}}},
    {"wd-03 (white-drive 3f)",              0, -1, 0,    3, {{1, 0x02}, {3, 0x82}, {4, 0x80}}},
    //   [2026-10-27 落地] 第六轮白驱扫描用户选 #11(wd-03) → 已写进 LUT_SOFT WW 组 B3/B4 = 0x82/0x80(见 v2.6)。
    //   [2026-10-27 选项B] 测试图已改坐标网格(每 64px 黑线), 白格=WW 被白驱过冲会闪、黑线=WB 不闪,
    //   故白格在黑线衬托下, 本组 5 档的过冲闪强度差可直观察觉(比对 5s 静止窗无效, 看刷新瞬间)。
    //   [2026-10-27 修] 套件恢复步已改 LUT_SOFT 白闪(原 LUT_GC 黑闪会误导判读), 重跑全程白闪。
};
constexpr int kLutExpCount = sizeof(kLutExperiments) / sizeof(kLutExperiments[0]);
constexpr int kLutExpWwGroup = 1;  // WW 组下标(0x21)


constexpr int UC8279_GRAY_LUT_GROUPS = 8;  // 0x20 .. 0x27
constexpr uint8_t UC8279_GRAY_VCOM = 0x97;  // placeholder VCOM — ⚠️ CALIBRATE

}  // namespace

UC8279Driver::UC8279Driver()
    : _w(BoardConfig::ACTIVE.displayWidth),
      _h(BoardConfig::ACTIVE.displayHeight),
      _wb(static_cast<uint16_t>(BoardConfig::ACTIVE.displayWidth / 8)),
      _bufferSize(static_cast<uint32_t>(BoardConfig::ACTIVE.displayWidth / 8) *
                  BoardConfig::ACTIVE.displayHeight) {}

uint32_t UC8279Driver::spiHz() const {
  return BoardConfig::ACTIVE.displaySpiHz != 0 ? BoardConfig::ACTIVE.displaySpiHz : 10000000;
}

PanelGeometry UC8279Driver::geometry() const { return {_w, _h, _wb, _bufferSize}; }

void UC8279Driver::powerOn(EpdBus& bus) {
  const int8_t pe = bus.pins().powerEnable;
  if (pe >= 0) {
    // [2026-11-06 割线诊断 v2] BOOTPWR_FORCE_GPIO12_LOW: 刷新路径同样把 GPIO12 钳低 ——
    //   否则 Home 首帧刷新会把 GPIO12 拉高, 死亡只是推迟到首刷, 实验被污染。
    //   强制拉低(而非 v1 的跳过): 即使有未排查到的第三处拉高路径也会被 LOW 覆写。
    //   面板不上电时首次刷新会因 BUSY 悬空卡到超时(约 30s 硬超时), 属预期, 不影响"活过 886ms"判读。
#if !BOOTPWR_FORCE_GPIO12_LOW
    digitalWrite(pe, HIGH);
    delay(50);  // e39p1 waits 50ms after BKLT before reset
#else
    digitalWrite(pe, LOW);
    Serial.printf("[BPWR] t=%lums powerOn-FORCED-LOW\n", (unsigned long)millis());
#endif
  }
}

void UC8279Driver::powerOff(EpdBus& bus) {
  const int8_t pe = bus.pins().powerEnable;
  // [2026-10-08 用户指令] GPIO12(屏供电)刷新结束不再拉低: 原 digitalWrite(pe, LOW) 在每次刷新的
  //   power-off 阶段把屏供电脚拉低(MEM 日志 GPIO12=0 的主要来源), 现整段注释, GPIO12 保持 HIGH。
  // if (pe >= 0) {
  //   digitalWrite(pe, LOW);  // cut panel logic power; e-paper holds the image
  // }
  (void)pe;  // pe 现仅占位, 避免 -Wunused-variable
}

// Register init — ported from the 3.98" NZ12 UC8279 (552x768) reference firmware
// (3.98 NZ12 UC8279 552x768(20260806).txt). Differences vs the older e39p1 path:
//   * adds the 0x91/0x90 "program-mode" scan table (replaces the old 0x61 TRES +
//     0x65 scan-address; the 9-byte table encodes source=768 / gate=552),
//   * Power Setting (0x01) byte0 is 0x43 (VDG DC-DC on) instead of the old 0x03,
//   * orientation stays config-driven via PSR byte1 (SHL/UD bits).
void UC8279Driver::sendConfig(EpdBus& bus) {
  const bool mirrorX = BoardConfig::ACTIVE.orientation.mirrorX;  // → SHL(bit2): 面板 SOURCE/列 = 屏上左右；false=0=非镜像
  const bool mirrorY = BoardConfig::ACTIVE.orientation.mirrorY;  // → UD (bit3): 面板 GATE/行   = 屏上上下；true=0(翻)
  const uint8_t kPsr0 = 0x3F;  // byte0: e39p1 base, never flipped for orientation
  uint8_t kPsr1 = 0x4A;
  if (mirrorX) kPsr1 |= 0x04;    // SHL bit2: 面板 SOURCE(列) 扫描方向 → 屏上左右（=1 则左右镜像）
  if (mirrorY) kPsr1 &= ~0x08;   // UD  bit3: 面板 GATE(行)   扫描方向 → 屏上上下（=0 则上下颠倒）
  bus.cmd(0x00);
  bus.data(kPsr0);
  bus.data(kPsr1);
  // ── MIRROR DEBUG: print PSR bytes + orientation + SHL/UD (from the SECOND byte) ──
  Serial.printf("[MIRROR] PSR(0x00)=0x%02X 0x%02X  mirrorX=%d mirrorY=%d  "
                "SHL(byte1.D2)=%d  UD(byte1.D3)=%d  panel=768x552\n",
                kPsr0, kPsr1, (int)mirrorX, (int)mirrorY,
                (int)((kPsr1 >> 2) & 1), (int)((kPsr1 >> 3) & 1));

  // [NZ12 2026-08-06] 0x91/0x90 程序模式扫描表：替代旧 0x61(768x600)/0x65 分辨率设置，
  // 9 字节编码 source=768 / gate=552（= 本面板实际物理栅格，552 行 × 768 列）。
  bus.cmd(0x91);
  bus.cmd(0x90);
  bus.data(0x00);
  bus.data(0x00);
  bus.data(0x02);
  bus.data(0xFF);
  bus.data(0x00);
  bus.data(0x00);
  bus.data(0x02);
  bus.data(0x27);
  bus.data(0x01);

  // 0x03: Power On (no BUSY wait, as in the demo)
  bus.cmd(0x03);
  bus.data(0x20);
  // 0x01: Power Setting — NZ12 用 0x43(开启 VDG 内部 DC-DC) 替代旧 0x03
  bus.cmd(0x01);
  bus.data(0x43);
  bus.data(0x00);
  bus.data(0x78);
  bus.data(0x78);
  bus.data(0x17);
  // 0x06: Booster Soft Start
  bus.cmd(0x06);
  bus.data(0x25);
  bus.data(0x25);
  bus.data(0x3C);
  // 0x82: VCOM
  bus.cmd(0x82);
  bus.data(0x3A);
  // 0x30: PLL — [2026-11-28 回退] 恢复恒写厂商原值 0x0F(原方案3 低电门控写法已删)。
  bus.cmd(0x30);
  bus.data(0x0F);
  // 0xE1: Gate Scan
  bus.cmd(0xE1);
  bus.data(0x02);
}

void UC8279Driver::loadLut(EpdBus& bus, const uint8_t* lut, uint8_t vcom) {
  bus.cmd(0x50);
  bus.data(vcom);

  for (int i = 0; i < 5; i++) {
    bus.cmd(static_cast<uint8_t>(0x20 + i));
    for (int j = 0; j < UC8279_LUT_GROUP; j++) {
      bus.data(lut[i * UC8279_LUT_GROUP + j]);
    }
  }
}

// [2026-10-22 LUTEXP] 实验专用全清管线: 与 display() 的差异仅三点 —— ①LUT/VCOM 由调用方指定;
//   ②旧帧 RAM(0x10) 恒写全白(实验统一以"RAM 旧态=白"分类像素, 使背景全部落入 WW 组);
//   ③每次走全量唤醒(powerOn + 0x07+0x00 退睡 + RST + sendConfig), 不依赖 warm 态, 确定性最强。
//   结尾 enterWarm() 驻车, 与正常 display() 的收尾状态一致, 不影响后续正常刷新。
void UC8279Driver::displayCustomLutFull(EpdBus& bus, const uint8_t* fb, const uint8_t* lut, uint8_t vcom) {
  powerOn(bus);                   // ① 面板逻辑电源(GPIO12 幂等拉高 + 稳定延时)
  bus.cmd(0x07); bus.data(0x00);  // ② 深睡退出码(非 0xA5 = 唤醒; 醒着时写 0x07=0x00 无害)
  delay(5);                       //    退睡后稳定时间(同 display() 全量分支)
  bus.reset();                    // ③ RST 脉冲
  sendConfig(bus);                // ④ 面板寄存器配置(PSR/PLL/VCOM/扫描表...)
  _inDeepSleep = false;           //    同步软件状态(同 display())
  _warm = false;
  // [DRAM 铁律 2026-10-22] 白帧缓冲用栈而非 static(.bss): 本管线仅 CMD:LUTEXP 调试路径使用,
  //   64B 瞬态栈占用不影响 DRAM total(铁律: 任何改动不得缩小 8-bit DRAM 堆区总大小)。
  constexpr uint16_t kChunk = 64;
  uint8_t white[kChunk];
  memset(white, 0xFF, kChunk);
  bus.cmd(0x10);                  // ⑤ 旧帧 RAM 写全白(实验基准: 所有背景像素 = 白→白, 落 WW 组)
  for (uint32_t off = 0; off < _bufferSize; off += kChunk) {
    const uint16_t n = (off + kChunk <= _bufferSize)
                           ? kChunk
                           : static_cast<uint16_t>(_bufferSize - off);
    bus.data(white, n);
  }
  bus.cmd(0x04);                                  // ⑥ 使能电荷泵
  bus.waitBusy("uc8279 config-0x04");             //    等电源稳定
  loadLut(bus, lut, vcom);                        // ⑦ 加载调用方指定的整表 LUT + VCOM
  Serial.printf("[REFRESH] panel=%dx%d mode=LUTEXP\n", _w, _h);
  writeFrame(bus, fb);                            // ⑧ 新帧(当前画面)写入 0x13
  bus.cmd(0x12);                                  // ⑨ 触发物理刷新
  bus.waitRefreshComplete("uc8279 refresh");      //    等 BUSY 释放(~0.9s @ GC 类波形)
  enterWarm(bus);                                 // ⑩ 关泵驻车(控制器醒着), 同正常收尾
}

// [2026-10-22 LUTEXP] 波形实验矩阵执行器(串口 CMD:LUTEXP 触发, 见 main.cpp handleSerialCmd)。
// 【作用】基于 LUT_GC 做单变量逐项实验, 实证解码 UC8279 相位字节语义。
//   每项流程: 构建补丁 LUT(按 groupMask 可打多个组) → 串口打印实验号/标签/WW 组 49B hex
//   → 白基准+当前画面全清 → 5s 观察窗(用户拍照) → LUT_GC 恢复刷(保证下一项起点干净)。
// 【入参】bus —— EPD 总线; fb —— 当前帧缓冲(实验前由 CMD 处理画好白底+黑条+标记文字)。
// 【返回值】无。阻塞 ~11.5s/项(0.9s 刷 + 5s 观察 + 0.9s 恢复/项); 7 项 ~80s。
//   [2026-10-22 套件精简] 四轮 25 项历史证据存档于工作记忆, v2.1 已落地生产表, 仅回归时再跑。
//   [2026-10-27 第五轮] 追加 4 项 SOFT WW 黑kick 帧数扫描(kick20/16/08/04), 见表内注释。
// 【观察判读·第六轮白驱扫描】本套件恢复步已改为白闪(LUT_SOFT, 见 runLutExperimentSuite ④),
//   全程白闪, 无 GC 黑闪干扰(此前用户报"LUTEXP 还是黑闪"即 GC 恢复步所致)。重点看:
//   ①【每个实验刷新瞬间的白闪强度】——不是 5s 静止窗(静止窗已是落地白态, 各档都白),
//     闪得越亮=白驱过冲越大(越像"亮一下"); 闪得越柔=越贴近背景白。
//   ②【静止窗终态白度】——白驱过低(wd-03 仅 3 帧)可能整页发灰/黑点/旧字残影(清不干净)。
//   选【闪最柔 且 终态仍干净无重影】的一档, 落地到 LUT_SOFT WW 组 B3/B4(改 0x8A/0x88 至该值)。
// [2026-10-27 LUTEXP on-screen index] 把当前实验序号画进 1bpp 帧缓冲, 让用户在屏上直接看到跑的是
//   第几号实验(与串口 [LUTEXP] === EXP#N 一一对应)。驱动器层无文本渲染, 内建 3x5 数字点阵(0-9)
//   就地放大绘制, 自包含、不引渲染器依赖。仅调试路径使用; 字体为 constexpr(rodata), 不增长 DRAM(.bss)。
//   位约定与 GfxRenderer::drawPixel 一致: byteIndex = y*wb + x/8, bit = 7-(x&7)(MSB 先);
//   黑=清 bit(0)、白=置 bit(1)。
namespace {
// 3x5 数字点阵: 每个数字 5 行, 每行 3 bit(对应列 0/1/2, bit2=最左列)
constexpr uint8_t kDigit3x5[10][5] = {
  {0b111, 0b101, 0b101, 0b101, 0b111}, // 0
  {0b010, 0b110, 0b010, 0b010, 0b111}, // 1
  {0b111, 0b001, 0b111, 0b100, 0b111}, // 2
  {0b111, 0b001, 0b111, 0b001, 0b111}, // 3
  {0b101, 0b101, 0b111, 0b001, 0b001}, // 4
  {0b111, 0b100, 0b111, 0b001, 0b111}, // 5
  {0b111, 0b100, 0b111, 0b101, 0b111}, // 6
  {0b111, 0b001, 0b010, 0b010, 0b010}, // 7
  {0b111, 0b101, 0b111, 0b101, 0b111}, // 8
  {0b111, 0b101, 0b111, 0b001, 0b111}, // 9
};

// 在 (x0,y0) 以 scale 倍放大画一个数字 n(0-9), 黑字(清 bit)。越界像素静默丢弃。
inline void lutExpDrawDigit(uint8_t* fb, int wb, int x0, int y0, int scale, int n) {
  if (n < 0 || n > 9) return;
  const uint8_t* g = kDigit3x5[n];
  for (int r = 0; r < 5; ++r) {
    uint8_t row = g[r];
    for (int c = 0; c < 3; ++c) {
      if (!(row & (0b100 >> c))) continue;            // 该列为空, 跳过
      for (int dy = 0; dy < scale; ++dy) {
        int y = y0 + r * scale + dy;
        if (y < 0) continue;
        for (int dx = 0; dx < scale; ++dx) {
          int x = x0 + c * scale + dx;
          if (x < 0) continue;
          int byteIdx = y * wb + (x >> 3);
          uint8_t bit = static_cast<uint8_t>(0x80 >> (x & 7));
          fb[byteIdx] &= ~bit;                        // 清 bit = 黑
        }
      }
    }
  }
}

// 把 (x,y,w,h) 矩形清成白底(置 bit), 用于每档重绘前擦掉上一档序号残留。
inline void lutExpClearBox(uint8_t* fb, int wb, int x, int y, int w, int h) {
  for (int yy = y; yy < y + h; ++yy) {
    if (yy < 0) continue;
    for (int xx = x; xx < x + w; ++xx) {
      if (xx < 0) continue;
      int byteIdx = yy * wb + (xx >> 3);
      uint8_t bit = static_cast<uint8_t>(0x80 >> (xx & 7));
      fb[byteIdx] |= bit;                            // 置 bit = 白
    }
  }
}

// 在屏中央偏下画当前实验序号(0-99): 先擦框再绘字, 与串口 EXP#N 对应。
void lutExpDrawIndex(uint8_t* fb, int wb, int w, int h, int index) {
  const int scale = 14;                  // 单格放大倍数 → 数字约 42x70 px, 屏上清晰
  const int digW = 3 * scale;           // 单数字宽
  const int digH = 5 * scale;           // 单数字高
  const int gap = scale;                // 两位数间隔
  int numW = (index >= 10 ? 2 * digW + gap : digW);
  int boxW = numW + 16, boxH = digH + 16;
  int boxX = w / 2 - boxW / 2;
  int boxY = h / 2 + 40;                // 在 "LUT EXP" 文字(居中偏上)下方, 网格之上(序号自带白框擦除网格)
  lutExpClearBox(fb, wb, boxX, boxY, boxW, boxH);
  int numX = w / 2 - numW / 2;
  int numY = boxY + 8;
  if (index >= 10) {
    lutExpDrawDigit(fb, wb, numX, numY, scale, index / 10);
    lutExpDrawDigit(fb, wb, numX + digW + gap, numY, scale, index % 10);
  } else {
    lutExpDrawDigit(fb, wb, numX, numY, scale, index);
  }
}
}  // namespace

void UC8279Driver::runLutExperimentSuite(EpdBus& bus, const uint8_t* fb) {
  // [DRAM 铁律 2026-10-22] 补丁表用栈而非 static(.bss): 245B 瞬态栈占用(仅套件运行期间),
  //   避免缩小 DRAM total。loopTask 栈余量充足(实验只在串口命令处理内运行)。
  uint8_t lut[5 * UC8279_LUT_GROUP];
  Serial.printf("[LUTEXP] suite start: %d experiments x (refresh + 5s dwell + GC restore), ~%ds total\n",
                kLutExpCount, (kLutExpCount * 11500 + 999) / 1000);
  for (int i = 0; i < kLutExpCount; ++i) {
    const LutExpDef& def = kLutExperiments[i];
    // ① 构建补丁表: 以 LUT_GC 为基底
    memcpy(lut, LUT_GC, sizeof(lut));
    if (def.srcGroup >= 0) {
      // 整组替换: WW 组 ← srcTable 的 srcGroup 组
      const uint8_t* src = (def.srcTable == 1 ? LUT_DU : LUT_GC) + def.srcGroup * UC8279_LUT_GROUP;
      memcpy(lut + kLutExpWwGroup * UC8279_LUT_GROUP, src, UC8279_LUT_GROUP);
    }
    for (int p = 0; p < def.patchCount; ++p) {
      // [第四轮] groupMask=0 → 仅 WW(旧行为); 非 0 → 同一补丁打到掩码内所有组
      // (各组行结构相同, 同一偏移语义对齐)
      const uint8_t mask = def.groupMask ? def.groupMask : static_cast<uint8_t>(1u << kLutExpWwGroup);
      for (int g = 0; g < 5; ++g) {
        if (mask & (1u << g)) {
          lut[g * UC8279_LUT_GROUP + def.patches[p].off] = def.patches[p].val;
        }
      }
    }
    // ② 打印实验头 + 补丁后 WW 组完整 hex(留证, 与照片逐一对应)
    Serial.printf("[LUTEXP] === EXP#%d %s ===\n", i, def.label);
    if (def.groupMask) {
      Serial.printf("[LUTEXP] groupMask=0x%02X (bit0=Vcom,1=WW,2=BW,3=WB,4=BB), patches:", def.groupMask);
      for (int p = 0; p < def.patchCount; ++p) {
        Serial.printf(" off%d=%02X", def.patches[p].off, def.patches[p].val);
      }
      Serial.println();
    }
    Serial.print("[LUTEXP] WW[0..48]:");
    for (int b = 0; b < UC8279_LUT_GROUP; ++b) {
      Serial.printf(" %02X", lut[kLutExpWwGroup * UC8279_LUT_GROUP + b]);
    }
    Serial.println();
    // ③ 跑实验刷新(白基准 + 当前画面 + 补丁 LUT)
    // [2026-10-27] 刷新前把当前实验序号画进帧缓冲, 屏上随档变化(与串口 EXP#N 对应)。
    //   fb 签名是 const(为匹配基类 PanelDriver 虚函数, 否则不被视为 override 落到基类空实现),
    //   但其实际指向可变的 frameBuffer, 故 const_cast 取可写指针用于画序号是安全的。
    uint8_t* wfb = const_cast<uint8_t*>(fb);
    lutExpDrawIndex(wfb, _wb, _w, _h, i);
    displayCustomLutFull(bus, fb, lut, 0x97);
    (void)esp_task_wdt_reset();  // [WDT] 刷新 ~0.9s, 喂一次狗防累计超时
    Serial.printf("[LUTEXP] EXP#%d refreshed, observe NOW (5s)...\n", i);
    // [2026-10-22 WDT 修复] 观察窗禁止整段 delay(5000): loopTask 已订阅 task_wdt(12:31 实测
    //   55s 阻塞 → TWDT abort 重启)。改为 100ms 分片, 每片喂一次狗; loopTask 未订阅时
    //   esp_task_wdt_reset 返回 NOT_FOUND, (void) 忽略, 无害。
    for (int slice = 0; slice < 50; ++slice) {
      (void)esp_task_wdt_reset();
      delay(100);
    }
    // ④ 白闪恢复(原 GC 黑闪恢复已改为白闪): 把面板拉回干净的【白】基准, 下一项从干净白起点开始。
    //   [2026-10-27 修复] 原设计用 LUT_GC 恢复 → 其 WW row0 B1=0x58(极性 01=黑驱)使每项末尾必现
    //   一次黑闪, 与白驱实验互相干扰, 即用户报"LUTEXP 还是黑闪"的主因(白驱实验本身刷的是白, 被
    //   紧跟的 GC 黑闪盖过)。现改 LUT_SOFT(白闪, v2.5 WW row0 = 01 02 04 8A 88)恢复 → 全程白闪,
    //   用户可干净对比各白驱档差异; LUT_SOFT 白驱 18 帧足以清掉低档实验的残留, 保证下一项起点干净。
    displayCustomLutFull(bus, fb, LUT_SOFT, 0x97);
    (void)esp_task_wdt_reset();  // [WDT] 恢复刷后补喂, 进入下一项前狗是饱的
    Serial.printf("[LUTEXP] EXP#%d restored via SOFT(white)\n", i);
  }
  Serial.println("[LUTEXP] suite DONE");
}

void UC8279Driver::writeFrame(EpdBus& bus, const uint8_t* fb) {
  // [SPI 提速 2026-10-21] 原实现按 kChunk=64 分块、每块一次完整 SPI 事务
  //   (beginTransaction + 4x digitalWrite + writeBytes + endTransaction), 一帧 768x552/8=52992B
  //   要打 1104 次事务, 仅事务框架开销就 ~18ms/帧。现改用 EpdBus::sendPlaneFlipped():
  //   cmd(0x13) 保持独立 CS 脉冲(与原 bus.cmd 一致), 随后整面数据在【单次 CS-low 事务】里
  //   逐行突发 —— 行序(y=_h-1 → 0)与每行字节数(_wb)和原循环逐字节一致, 仅事务粒度合并,
  //   字节流零差异。该原语已被 UC8253(X3) 差分路径在真机上验证。
  bus.sendPlaneFlipped(0x13, fb, _h, _wb);
}

void UC8279Driver::writeOldFrame(EpdBus& bus, const uint8_t* prev) {
  // [SPI 提速 2026-10-21] 同 writeFrame(): 差分基准帧(0x10)也走单次 CS-low 突发,
  //   行序/字节与原 kChunk=64 分块循环逐字节一致, 事务 1104 次 → 1 次。
  bus.sendPlaneFlipped(0x10, prev, _h, _wb);
}

void UC8279Driver::begin(EpdBus& bus) {
  // [BPWR 2026-11-06] P3b/P3c 诊断打点: RST 脉冲与寄存器配置(sendConfig)的边界。
  //   before-RST 有而 RST-done 没有 → 死在 RST 瞬间; RST-done 有而 begin-done 没有 → 死在 sendConfig SPI 写入段。
  Serial.printf("[BPWR] t=%lums P3b-before-RST\n", (unsigned long)millis());
  bus.reset();        // RST pulse (panel already powered via EpdBus power-enable)
  Serial.printf("[BPWR] t=%lums P3c-RST-done\n", (unsigned long)millis());
  sendConfig(bus);    // initialize the controller
  powerOff(bus);      // e39p1 leaves the panel off between refreshes
  Serial.printf("[BPWR] t=%lums P3c-begin-done\n", (unsigned long)millis());
  _screenOn = false;
  // [2026-10-09] begin() 走的是「RST 脉冲 + 重新下发寄存器」, 控制器硬件复位后必然是醒的,
  //   故清掉深睡标志, 避免与硬件状态失同步(否则后续 display() 结尾的 deepSleep() 会被误跳过)。
  _inDeepSleep = false;
  // [warm 2026-10-21] RST 已把控制器打回全配置醒态, warm 标志同步清零,
  //   否则下一帧 display() 会误走"快速唤醒"分支而漏掉 RST+sendConfig。
  _warm = false;
}

void UC8279Driver::display(EpdBus& bus, const uint8_t* fb, const uint8_t* prev, RefreshMode mode, bool turnOff) {

  if (_warm) {
    // [warm 快速唤醒 2026-10-21] 上一帧尾巴 enterWarm() 只发了 0x02(关泵), 控制器醒着且寄存器
    //   配置(PSR/扫描表/PLL/VCOM/闸极扫描)完整保留 → 跳过 powerOn(GPIO12 从未拉低, 省其内 50ms
    //   delay)、0x07 退睡、RST 脉冲、sendConfig 整段重配, 只重发"上电配置"半段(0x01 Power Setting
    //   + 0x06 Booster Soft Start, 与 sendConfig() :221-232 逐字节一致)。公共路径随后的
    //   0x04+waitBusy("config-0x04") 负责重新开启面板电源并等其稳定。_inDeepSleep 恒为 false
    //   (warm 与全睡互斥), 无需发 0x07/0x00 退睡码。
    bus.cmd(0x01);  // Power Setting(同 sendConfig: 0x43=VDG 内部 DC-DC 开, 即重新使能电荷泵)
    bus.data(0x43);
    bus.data(0x00);
    bus.data(0x78);
    bus.data(0x78);
    bus.data(0x17);
    bus.cmd(0x06);  // Booster Soft Start(同 sendConfig)
    bus.data(0x25);
    bus.data(0x25);
    bus.data(0x3C);
    _warm = false;  // 已回到全配置醒态; 泵/面板重新上电由公共路径的 0x04+waitBusy 完成
  } else {
    powerOn(bus);   // ① assert BKLT（== e39p1: bklt=1; delay 50ms）
    // [2026-10-09] 退出每帧深睡: 进深睡是 0x07+0xA5(见 deepSleep()), 退出必须写 0x07+非A5(此处 0x00,
    //   依据 Uc8279Driver.cpp:430 注释"写其它值=唤醒")。GPIO12 保持 HIGH 的"每帧深睡"状态 A 下仅靠 RST 脉冲
    //   退出不可靠→控制器仍睡→sendConfig 指令被吞→cmd(0x04) 后 BUSY 卡 HIGH→waitBusy 空转数秒(见 EpdBus.cpp:173
    //   30s 硬超时)。故每次刷新起点先发退出深睡命令, 再 reset+sendConfig, 对齐"整机深睡唤醒(GPIO12 掉电→RST 必灵)"的可靠性。
    bus.cmd(0x07); bus.data(0x00);  // Deep Sleep 退出码(非 0xA5 = 唤醒)
    delay(5);                        // 退出深睡后留少许稳定时间
    bus.reset();    // ② RST pulse（== e39p1: reset()）
    sendConfig(bus);// ③ 面板寄存器配置（== e39p1: sendConfig()）
    _inDeepSleep = false;  // [2026-10-09] 已退出深睡(0x07+0x00 + RST + 重配寄存器), 控制器醒着
    _warm = false;         // [warm 2026-10-21] 走到全量分支说明 warm 已失效(5s 空闲深睡/begin), 同步清标志
  }

  const bool useGc = (mode == RefreshMode::Full || mode == RefreshMode::Half);
  // [2026-11-28 回退] DU 软着陆 duSoftland 选择标志已删(表已撤, 见 LUT_DU 原表位置上方
  //   回退注释) —— 差分帧恢复恒用 LUT_DU / LUT_DU_BLACKBASE。
  // [2026-10-22 白刷 v2(final)] _softClearNext 预约链路(10 文件调用点)指向 LUT_SOFT 表。
  //   v3 柔和调优(把 B4 当"白驱帧数"0x8A→0x5A)真机证伪: 时长不变 1083ms + 末态全黑
  //   → B4 是极性字节(0x5A 的 bit7-6=01=黑驱成了末驱), 已整体回退到真机验证过的 v2
  //   (= LUT_GC 唯一 1 字节差: WW B1 0x58→0x18 去黑 kick)。帧数字段未破解, 详见表定义处注释。
  const bool softClear = _softClearNext;
  _softClearNext = false;
  // [2026-11-06 深度清屏] deep 预约优先级高于 soft: 两者都预约时 deep 赢(深度清是更强的意图)。
  // [2026-11-06 双遍清屏] _deepClearNext 升级为档位: 0=无, 1=单遍 LUT_GC_DEEP, 2=双遍
  //   (第一遍白刷 LUT_SOFT → 0x02 断电静置 200ms → 第二遍黑刷 LUT_GC_DEEP, 第二遍在刷新尾部
  //   doublePending 块执行)。与"单表两段式"的本质区别: 两遍之间夹一次完整 power-off 泄放+
  //   静置窗口, 粒子先停稳再被二次驱动(单 LUT 物理上做不到)。实证: 单遍 v1/v2 均仍撤场噪点。
  const uint8_t deepMode = _deepClearNext;
  _deepClearNext = 0;
  const bool deepClear = (deepMode != 0);
  // 双遍只在 e39p1 的 GC 分支有意义; 其它面板/模式即使置档 2 也按无双遍处理(不跑第二遍)。
  const bool doublePending = (BoardConfig::isE39P1() && useGc && deepMode == 2);

  // [2026-11-07 黑基准差分] 0x10(old RAM) 写入四态分支。共享 64B 分块缓冲(两常量流分支互斥,
  //   各自 memset 成所需色后再发 —— 不新增静态数组, DRAM 铁律合规):
  //     ① prev=kBlackOldRamSentinel()  → 写全黑(黑基准建立帧, 每会话一次);
  //     ② prev=真实指针               → 写上一帧(常规差分);
  //     ③ prev=nullptr + _skipOldRamWrite → 不写(黑基准常驻, DU 对比黑 old);
  //     ④ prev=nullptr(默认)          → 写全白(常规 baseless 语义, 兼容现状)。
  constexpr uint16_t kChunk = 64;
  static uint8_t planeChunk[kChunk];
  if (prev == kBlackOldRamSentinel()) {
    // [2026-11-07 黑基准差分·建立帧] prev=哨兵 → 控制器 old RAM(0x10) 写【全黑常量流】:
    //   不读 prev 指针(假地址); 写完 old RAM=黑, GC 把面板强驱到新帧, 之后每帧
    //   prev=nullptr+skip → 0x10 不再写, 黑基准常驻。
    memset(planeChunk, 0x00, kChunk);
    bus.cmd(0x10);
    for (uint32_t off = 0; off < _bufferSize; off += kChunk) {
      const uint16_t n = (off + kChunk <= _bufferSize)
                             ? kChunk
                             : static_cast<uint16_t>(_bufferSize - off);
      bus.data(planeChunk, n);
    }
  } else if (prev != nullptr) {
    writeOldFrame(bus, prev);
  } else if (_skipOldRamWrite) {
    // [2026-11-07 黑基准差分] 黑基准模式下跳过 0x10 写入: 控制器 old RAM 保持上次写入的
    //   全黑(建立帧经 kBlackOldRamSentinel 写入, 中途无人再写 0x10), DU/GC 对比 黑old vs 新帧。
  } else {
    memset(planeChunk, 0xFF, kChunk);
    bus.cmd(0x10);
    for (uint32_t off = 0; off < _bufferSize; off += kChunk) {
      const uint16_t n = (off + kChunk <= _bufferSize)
                             ? kChunk
                             : static_cast<uint16_t>(_bufferSize - off);
      bus.data(planeChunk, n);
    }
  }
  bus.cmd(0x04);
  bus.waitBusy("uc8279 config-0x04");
  
  const uint8_t* lut = LUT_DU;
  uint8_t vcom = 0xD7;
#ifdef FLASH_SOFT_DU
  // [2026-12-01 稀疏页自适应] 新帧白色占比 >90% → 视为稀疏页(两三行字/章节尾/首页),
  //   换用 W40 表(白驱 32→40 帧)多给欠驱粒子推到贴墙的余量。判定与选择在下方 DU 分支。
  bool sparsePage = false;
#endif
  if (BoardConfig::isE39P1()) {
    if (useGc) {
      // [2026-10-22 白刷 v2.1] soft 预约 → LUT_SOFT(= GC 5 字节差: 全组 row0 B1 砍 22 帧
      //   不驱 padding + WW 去黑 kick, 极性位全部厂商原值; 基于 12.86ms/帧 + 地板模型
      //   预期 880→~600ms); 普通 Full/Half 仍走 LUT_GC。
      //   [2026-11-06 深度清屏 v2] deep 预约 → LUT_GC_DEEP(WW/BW/WB 恢复总功 24→58 帧,
      //     单相位 ≤14 帧对称加深), 优先于 soft。v1 单相位 46 帧过冲会撤场噪点, 已废。
      //   [2026-11-06 双遍清屏] 档 2 第一遍 = LUT_SOFT(白刷 ~600ms, 先把粒子拉到白位), 第二遍
      //     黑刷 LUT_GC_DEEP 留到刷新尾部 doublePending 块执行(中间隔 0x02 断电+200ms 静置)。
      lut = deepClear ? (doublePending ? LUT_SOFT : LUT_GC_DEEP)
                      : (softClear ? LUT_SOFT : LUT_GC);
      vcom = 0x97;  // 显式全清：黑闪强清，用于菜单切换/周期 GC 重饱和
    } else {
      // [2026-11-09 黑基浅字修复] 黑基模式(_skipOldRamWrite=台账恒黑)专用表: BB 组黑驱
      //   1→14 帧, 治"新帧黑字落在物理白像素上被 BB 轻推 1 帧拉不黑"的浅字(唯一差异=BB,
      //   帧预算内总时长不变, 见 LUT_DU_BLACKBASE 定义处注释)。常规 DU 不受影响。
      //   [2026-11-10 编译开关] 未定义 FLASH_SOFT_DU 时 setSkipOldRamWrite 永不会被置位
      //   (setBlackBaseMode 整体 no-op), 此处编译期恒走 LUT_DU, 二进制与接入前一致。
      //   [2026-11-28 回退] 原 SOFTLAND 三目选择已撤(见 LUT_DU 原表位置上方回退注释)。
#ifdef FLASH_SOFT_DU
      if (_skipOldRamWrite) {
        // [2026-12-01 稀疏页自适应] 统计新帧白色位占比: 白=1(0xFF=全白, begin() memset 实锤),
        //   全帧 _wb*_h 字节 popcount 扫描 ≈1-2ms(render 任务内, 不碰堆)。整数字避免浮点:
        //   ones/(total*8) > 0.9 ⇔ ones*10 > total*72(384K×10=3.8M, uint32 无溢出)。
        uint32_t total = (uint32_t)_wb * _h;
        uint32_t ones = 0;
        for (uint32_t i = 0; i < total; i++) ones += __builtin_popcount(fb[i]);
        sparsePage = ones * 10 > total * 72;
        lut = sparsePage ? LUT_DU_BLACKBASE_W40 : LUT_DU_BLACKBASE;
      } else {
        lut = LUT_DU;
      }
#else
      lut = LUT_DU;
#endif
      vcom = 0xD7;  // 默认翻页：差分 DU，快且不闪
    }
  } else {
    lut = useGc ? LUT_GC : LUT_DU;  // 非 NZ12 板型不动(行格式解码仅对 NZ12 UC8279 验证)
    vcom = useGc ? 0x97 : 0xD7;
  }
  // [2026-11-10 编译开关] duModeName 在 #ifdef 内取好(每个分支都是完整语句), printf 表达式
  //   里只引用变量 —— 教训: 在嵌套三目的中段插 #ifdef, 会把 "?:" 拆进不同预处理分支,
  //   各分支语法不完整 → "expected ')' before ':'"(2026-11-10 实际踩坑)。
  //   [2026-11-28 回退] "+land30" 后缀随软着陆表一并撤回, 模式名恢复原状。
#if defined(FLASH_SOFT_DU)
  const char* duModeName = _skipOldRamWrite ? (sparsePage ? "DU-BB14+w40sp(diff)" : "DU-BB14+w32(diff)")
                                            : "DU(diff)";
#else
  const char* duModeName = "DU(diff)";
#endif
  loadLut(bus, lut, vcom);
  Serial.printf("[REFRESH] panel=%dx%d mode=%s\n", _w, _h,
                (BoardConfig::isE39P1()
                     ? (useGc ? (deepClear ? (doublePending ? "GC-2pass(p1 white)" : "GC-deep(58f+land30)")
                                           : (softClear ? "SOFT(white-flash 40f)" : "GC(full-clear)"))
                              : duModeName)
                     : (useGc ? (softClear ? "GC(full-clear, soft-fallback)" : "GC(full-clear)") : "DU(fast)")));
  // ⑥ 写新帧(0x13) → 物理刷新(0x12) → BUSY 等待
  writeFrame(bus, fb);
  bus.cmd(0x12);
  bus.waitRefreshComplete("uc8279 refresh");

  // ⑦ [warm 2026-10-21] 刷新结束 → 轻量驻车 enterWarm(): 只发 0x02 关电荷泵(撤电场→防静止花屏,
  //    与原 deepSleep() 的防花屏手段完全一致), 【不发】0x07/0xA5 → 控制器醒着、寄存器配置保留,
  //    下一帧走快速唤醒(跳 powerOn/RST/sendConfig 整段重配)。真正的控制器深睡改由空闲计时触发:
  //    main.cpp screenPowerOff()(空闲 kScreenIdleOffMs=5s, 按键/推屏即重置计时)与整机
  //    enterDeepSleep() 调 deepSleep()(0x02+0x07/0xA5+powerOff)。不拉低 GPIO12。
  enterWarm(bus);   // 每帧刷新后 warm 驻车(含 [EPD] log)

  // [2026-11-06 双遍清屏] 档 2 第二遍(黑刷): 第一遍白刷已把粒子拉到白位, 此刻泵已关(enterWarm 的
  //   0x02)、面板无电场 → 静置 200ms 让粒子机械停稳+残余电荷泄放; 然后快速唤醒(与 display() 头部
  //   _warm 分支逐字节一致, 无 RST → 控制器 RAM(0x10 白基准/0x13 新帧)完整保留)用 LUT_GC_DEEP
  //   黑闪强驱一轮, 把末态钉死。0x13 理论上无需重写(RAM 保留), 此处仍重发作保险(单次 SPI 突发)。
  if (doublePending) {
    delay(200);     // 静置窗口: 无场停稳(远小于 TWDT 5s, 无需喂狗)
    bus.cmd(0x01);  // Power Setting(0x43=VDG 内部 DC-DC 开, 重新使能电荷泵; 同 display() warm 分支)
    bus.data(0x43);
    bus.data(0x00);
    bus.data(0x78);
    bus.data(0x78);
    bus.data(0x17);
    bus.cmd(0x06);  // Booster Soft Start(同 display() warm 分支)
    bus.data(0x25);
    bus.data(0x25);
    bus.data(0x3C);
    _warm = false;
    bus.cmd(0x04);
    bus.waitBusy("uc8279 config-0x04(p2)");  // 面板重新上电并等稳定
    loadLut(bus, LUT_GC_DEEP, 0x97);         // 第二遍黑刷: 深度 GC 波形(vcom 0x97 与 GC 分支一致)
    writeFrame(bus, fb);                     // 保险重写新帧(RAM 理论已保留)
    bus.cmd(0x12);                           // 物理刷新
    bus.waitRefreshComplete("uc8279 refresh");
    enterWarm(bus);                          // 收尾回到 warm 驻车, 与普通帧尾一致
    Serial.printf("[REFRESH] panel=%dx%d mode=GC-2pass(p2 deep)\n", _w, _h);
  }
  (void)turnOff;
}

void UC8279Driver::displayWindow(EpdBus& bus, const uint8_t* fb, const uint8_t* prev,
                                  uint16_t x, uint16_t y, uint16_t w, uint16_t h, bool turnOff) {
  // [e39p1 差分刷新 2026-08-03] prev 非空时旧 RAM 写「上一帧的列带」→ 差分；否则写全白。
  (void)y;     // 仅支持全高列带：忽略 y（应恒为 0）
  (void)h;     // 仅支持全高列带：忽略 h（应恒为全帧高）
  if (_warm) {
    // [warm 快速唤醒 2026-10-21] 同 display(): 跳过 powerOn/0x07 退睡/RST/sendConfig 整段重配,
    //   只重发"上电配置"半段(0x01+0x06, 与 sendConfig() 逐字节一致); 公共路径随后的
    //   0x04+waitBusy("window-0x04") 重新开启面板电源。Y 窗口保持控制器默认全高(与原路径一致)。
    bus.cmd(0x01);  // Power Setting(0x43=VDG 内部 DC-DC 开, 重新使能电荷泵)
    bus.data(0x43);
    bus.data(0x00);
    bus.data(0x78);
    bus.data(0x78);
    bus.data(0x17);
    bus.cmd(0x06);  // Booster Soft Start
    bus.data(0x25);
    bus.data(0x25);
    bus.data(0x3C);
    _warm = false;  // 已回到全配置醒态
  } else {
    powerOn(bus);   // ① 断言 BKLT（面板逻辑上电）
    // [2026-10-09] 退出每帧深睡(同 display()): 0x07+0x00 退出深睡, 避免 RST 在 GPIO12 保持 HIGH 的状态 A 下
    //   退不出 0x07/0xA5 锁存, 导致唤醒后 sendConfig 被吞、BUSY 卡 HIGH→waitBusy 空转数秒。
    bus.cmd(0x07); bus.data(0x00);  // Deep Sleep 退出码(非 0xA5 = 唤醒)
    delay(5);
    bus.reset();    // ② RST 脉冲
    sendConfig(bus);// ③ 面板寄存器配置（Y 窗口保持控制器默认全高）
    _inDeepSleep = false;  // [2026-10-09] 同 display(): 已退出深睡, 控制器醒着
    _warm = false;         // [warm 2026-10-21] 全量分支同步清 warm 标志
  }

  // ④ 设 RAM X(列) 地址窗口为列带（字节单位，夹紧到 [0,_wb-1]）
  const uint16_t x0b = static_cast<uint16_t>(x / 8);
  uint16_t x1b = static_cast<uint16_t>((x + w - 1) / 8);
  if (x1b >= _wb) x1b = static_cast<uint16_t>(_wb - 1);
  bus.cmd(0x44); bus.data(static_cast<uint8_t>(x0b & 0xFF));  // RAM X start (byte)
  bus.cmd(0x45); bus.data(static_cast<uint8_t>(x1b & 0xFF));  // RAM X end   (byte)

  // ⑤⑦ 共用：列带字节数（每行）与分块大小（提到块外，供旧 RAM 写与新帧写共用）
  constexpr uint16_t kChunk = 64;
  const uint16_t bandBytes = static_cast<uint16_t>(x1b - x0b + 1);  // 每行字节数

  {
    if (prev != nullptr) {
      bus.cmd(0x10);
      for (uint32_t row = 0; row < _h; ++row) {
        // 行序反转：帧缓冲行 (_h-1-row) → 物理行 row；列带字节从 (x/8) 起
        const uint8_t* rowPtr = prev + static_cast<uint32_t>(_h - 1 - row) * _wb + x0b;
        for (uint16_t off = 0; off < bandBytes; off += kChunk) {
          const uint16_t n = (off + kChunk <= bandBytes) ? kChunk : static_cast<uint16_t>(bandBytes - off);
          bus.data(rowPtr + off, n);
        }
      }
    } else {
      static uint8_t white[kChunk];
      memset(white, 0xFF, kChunk);
      bus.cmd(0x10);
      for (uint32_t row = 0; row < _h; ++row) {
        const uint8_t* rowPtr = fb + static_cast<uint32_t>(_h - 1 - row) * _wb + x0b;
        for (uint16_t off = 0; off < bandBytes; off += kChunk) {
          const uint16_t n = (off + kChunk <= bandBytes) ? kChunk : static_cast<uint16_t>(bandBytes - off);
          bus.data(rowPtr + off, n);
        }
      }
    }
  }
  bus.cmd(0x04);
  bus.waitBusy("uc8279 window-0x04");

  loadLut(bus, LUT_DU, 0xD7);
  Serial.printf("[REFRESH] panel=%dx%d mode=DU(window) fbColumn=(%d..%d)\n", _w, _h, (int)x0b, (int)x1b);

  // ⑦ 新帧(0x13) 写列带数据（行序反转同上）
  bus.cmd(0x13);
  for (uint32_t row = 0; row < _h; ++row) {
    const uint8_t* rowPtr = fb + static_cast<uint32_t>(_h - 1 - row) * _wb + x0b;
    for (uint16_t off = 0; off < bandBytes; off += kChunk) {
      const uint16_t n = (off + kChunk <= bandBytes) ? kChunk : static_cast<uint16_t>(bandBytes - off);
      bus.data(rowPtr + off, n);
    }
  }
  bus.cmd(0x12);
  bus.waitRefreshComplete("uc8279 window refresh");

  // ⑧ 复位 RAM X 窗口为全宽，避免影响后续 display() 的全量写入
  bus.cmd(0x44); bus.data(0x00);
  bus.cmd(0x45); bus.data(static_cast<uint8_t>(_wb - 1));

  // ⑨ [warm 2026-10-21] 刷新结束 → warm 驻车(同 display(): 0x02 关泵防花屏, 不发 0x07/0xA5)。
  //    真正的控制器深睡由 main.cpp 空闲计时(kScreenIdleOffMs=5s)/整机深睡调 deepSleep() 承担。
  enterWarm(bus);   // 每帧(列带)刷新后 warm 驻车(含 [EPD] log)
  (void)turnOff;
}

void UC8279Driver::deepSleep(EpdBus& bus) {
  // [2026-10-09 每帧深睡回归] 幂等守卫: 控制器已在深睡(状态 A)时, 再次 deepSleep() 必须直接返回。
  //   典型触发: main.cpp:1491 screenPowerOff() 空闲熄屏——此时上一帧刷新结尾(:352/:427 deepSleep)
  //   已让控制器进 0x07/0xA5, 重复调用发 0x02 会被睡着的控制器吞掉 → BUSY 停在"忙"电平
  //   (本驱动 busyPolarity=ActiveLow, 走 EpdBus.cpp:186-197 的 do-while) → 空转到 30s 硬超时,
  //   把渲染任务/loop 堵死 30s(实测 [38101] Wait complete: uc8279 power-off (30001 ms) +
  //   [LOOP] New max loop duration: 30001 ms)。
  //   已睡状态本身就是"不刷新 + 电荷泵高压全关 + 控制器不响应"的静止态——正是要保的目标态,
  //   重复进入无任何收益, 故零 SPI、零等待直接返回。
  if (_inDeepSleep) {
    Serial.printf("[EPD] deep sleep already entered (skip: controller asleep, no SPI, no BUSY wait)\n");
    return;
  }
  // [PWR-CLEAN 2026-08-20] 修复断电后画面缓慢变浅: 必须先受控关高压, 再进 Deep Sleep, 最后切 VDDIO。
  // 作用: bus.cmd(0x02) = UC8279 Power OFF 命令, 关闭内部 charge pump(VGH/VGL/VSH/VSL/VCOM);
  //       bus.waitBusy(...) = 轮询 BUSY_N 直到控制器确认高压已安全泄放(低有效, 释放=高);
  //       若直接切 VDDIO, 高压电容无受控泄放通路, 会经面板源极/栅极缓慢漏掉 → 电泳粒子被重驱动 → 变浅。
  // 顺序严格遵循参考固件 EPD_sleep: 0x02(+waitBusy) → 0x07+0xA5 → 切 VDDIO。
  // [2026-10-09] 关电荷泵的 BUSY 等待实测只需 54~61ms(见 [EPD] 上一行 Wait complete), 但一旦
  //   控制器处于异常/睡死状态 BUSY 会一直停在"忙"电平, waitBusy 会空转到默认 30s 硬超时把整机
  //   卡住。故此处临时把超时压到 1s(正常值 10 倍余量, 足够电荷泵受控泄放), 用完恢复默认 30s。
  // [2026-11-26 回退] 2026-11-20 曾在此加 0x02 前 150ms 静置(方案1, 撤场软着陆), 用户实测
  //   满电闲置残影浮现加重, 怀疑该窗口改变撤场起点状态所致, 整体撤回对照归因。回退提交见
  //   docs/low-battery-ghosting-analysis.md 状态区。
  bus.setBusyTimeoutMs(1000);
  bus.cmd(0x02);
  bus.waitBusy("uc8279 power-off");
  bus.setBusyTimeoutMs(30000);  // 恢复默认(刷新等待仍保留 30s 上限)
  bus.cmd(0x07);
  bus.data(0xA5);       // Deep Sleep 激活码(必须 0xA5; 写其它值=唤醒)
  powerOff(bus);        // 切 VDDIO(面板逻辑使能); 双稳态墨水屏保留最后画面; 不碰 GPIO12
  _screenOn = false;
  _inDeepSleep = true;  // 控制器已睡 → 后续 deepSleep() 走幂等跳过分支
  _warm = false;        // [warm 2026-10-21] 全睡与 warm 互斥: 进 0x07/0xA5 后保温热态不复存在
  // [2026-10-09] 每帧刷新后深睡的 log: 用于排查静止花屏。deepSleep 本身不动 GPIO12(供电脚保持 HIGH),
  // 故按键仍可唤醒; 完整深睡(GPIO12 拉低)由调用方 PowerManager 隔离在 deepSleep() 返回后另行处理。
  Serial.printf("[EPD] deep sleep entered (0x07/0xA5); GPIO12 untouched, keys can wake\n");
}

// [warm 保温热态 2026-10-21] 每帧刷新后的轻量驻车: 0x02 关电荷泵(撤电场→防静止花屏, 与原每帧
//   deepSleep() 的防花屏手段一致)但【不发】0x07/0xA5 —— 控制器保持醒着, PSR/扫描表/PLL/VCOM
//   等寄存器配置完整保留, 下一帧 display()/displayWindow() 头部走快速唤醒分支
//   (跳 powerOn 的 50ms delay / 0x07 退睡 / RST 脉冲 / sendConfig 整段重配, 省约 90~100ms/帧)。
//   真正的控制器深睡(0x07/0xA5+powerOff)由 deepSleep() 承担: main.cpp 空闲断屏
//   (screenPowerOff, kScreenIdleOffMs=5s, 按键/推屏经 g_lastActivityMs 重置计时)与整机
//   深睡(enterDeepSleep)两条路径调用 —— 即"无操作 5s 才 deep sleep entered, 有操作重置计时"。
void UC8279Driver::enterWarm(EpdBus& bus) {
  if (_inDeepSleep) {
    // 控制器已处 0x07/0xA5 全睡: 此时发 0x02 会被睡着的控制器吞掉 → BUSY 停"忙"电平 →
    // waitBusy 空转 30s(见 deepSleep() 幂等守卫注释)。防御性直接返回, 交给唤醒路径全量处理。
    Serial.printf("[EPD] warm park skipped (controller in 0x07/0xA5 deep sleep)\n");
    return;
  }
  if (_warm) return;  // 已是保温热态, 重复 0x02 零收益, 幂等跳过(零 SPI)
  // [2026-11-26 回退] 2026-11-20 曾在此加 0x02 前 150ms 静置(方案1), 用户实测满电闲置残影
  //   浮现加重, 已整体撤回对照归因(详见 deepSleep() 同日注释)。
  // 0x02 Power OFF + 受控泄放(与 deepSleep() 相同: 正常 ~54-61ms; 控制器异常时 1s 硬超时防卡死)
  bus.setBusyTimeoutMs(1000);
  bus.cmd(0x02);
  bus.waitBusy("uc8279 power-off");
  bus.setBusyTimeoutMs(30000);  // 恢复默认(刷新等待仍保留 30s 上限)
  // 【不发 0x07/0xA5】控制器醒着 = "保温热态": 无成像电场(不花屏) + 配置保留(可快速唤醒)。
  _warm = true;
  _screenOn = false;
  Serial.printf("[EPD] warm park (0x02 pump off, controller awake); next refresh fast-wake\n");
}


void UC8279Driver::enterGrayMode(EpdBus& bus) {
  if (_inGrayMode) return;
  powerOn(bus);     // ① assert BKLT (== e39p1: bklt=1; delay 50ms)
  // [2026-10-09] 与 display()/displayWindow() 同构: 先 0x07+0x00 退出每帧深睡再复位, 否则睡着的
  //   控制器会吞掉 sendConfig → 后续写 RAM/刷新异常(灰度路径当前由 enable4Gray=false 关闭, 预防性对齐)。
  bus.cmd(0x07); bus.data(0x00);
  delay(5);
  bus.reset();      // ② RST pulse
  sendConfig(bus);  // ③ PSR 0x3F already has the KW (4-gray) bit; config is identical to B/W
  _inDeepSleep = false;  // [2026-10-09] 同 display(): 已退出深睡, 控制器醒着
  _warm = false;         // [warm 2026-10-21] 灰度路径恒走全量 RST+sendConfig, warm 已失效
  {
    constexpr uint16_t kChunk = 64;
    static uint8_t white[kChunk];
    memset(white, 0xFF, kChunk);
    bus.cmd(0x10);
    for (uint32_t off = 0; off < _bufferSize; off += kChunk) {
      const uint16_t n = (off + kChunk <= _bufferSize) ? kChunk : static_cast<uint16_t>(_bufferSize - off);
      bus.data(white, n);
    }
    bus.cmd(0x13);
    for (uint32_t off = 0; off < _bufferSize; off += kChunk) {
      const uint16_t n = (off + kChunk <= _bufferSize) ? kChunk : static_cast<uint16_t>(_bufferSize - off);
      bus.data(white, n);
    }
  }
  _inGrayMode = true;
}

void UC8279Driver::writeGrayPlane(EpdBus& bus, const uint8_t* plane, uint8_t ramCmd) {
  constexpr uint16_t kChunk = 64;
  bus.cmd(ramCmd);
  for (int row = static_cast<int>(_h) - 1; row >= 0; --row) {
    const uint8_t* rowPtr = plane + static_cast<uint32_t>(row) * _wb;
    for (uint32_t off = 0; off < _wb; off += kChunk) {
      const uint16_t n = (off + kChunk <= _wb) ? kChunk : static_cast<uint16_t>(_wb - off);
      bus.data(rowPtr + off, n);
    }
  }
}

void UC8279Driver::loadLut4Gray(EpdBus& bus) {

  bus.cmd(0x50);
  bus.data(UC8279_GRAY_VCOM);
  for (int i = 0; i < UC8279_GRAY_LUT_GROUPS; i++) {
    bus.cmd(static_cast<uint8_t>(0x20 + i));
    // cycle the 5 GC groups across the 8 4-gray registers as a stand-in waveform
    const uint8_t* src = LUT_GC + (i % 5) * UC8279_LUT_GROUP;
    for (int j = 0; j < UC8279_LUT_GROUP; j++) {
      bus.data(src[j]);
    }
  }
}

void UC8279Driver::displayGrayscaleBase(EpdBus& bus, const uint8_t* fb, RefreshMode fallback, bool turnOff) {
  (void)fallback;
  (void)turnOff;

  enterGrayMode(bus);
}

void UC8279Driver::preconditionGrayscale(EpdBus& bus, uint16_t x, uint16_t y, uint16_t w, uint16_t h) {
  (void)bus;
  (void)x;
  (void)y;
  (void)w;
  (void)h;
  // UC8279 KW mode self-conditions via its 4-gray LUT — no separate settle pass.
}

void UC8279Driver::copyGrayscaleLsb(EpdBus& bus, const uint8_t* lsb) {
  if (!lsb) {
    _lsbValid = false;
    return;
  }
  enterGrayMode(bus);              // first call of a gray page: power-on + white baseline
  writeGrayPlane(bus, lsb, 0x10);  // LSB bit-plane -> OLD RAM (DTM1)
  _lsbValid = true;
}

void UC8279Driver::copyGrayscaleMsb(EpdBus& bus, const uint8_t* msb) {
  if (!msb || !_lsbValid) return;  // MSB only valid after the LSB was written
  writeGrayPlane(bus, msb, 0x13);  // MSB bit-plane -> NEW RAM (DTM2)
}

void UC8279Driver::writeGrayscalePlaneStrip(EpdBus& bus, GrayPlane plane, const uint8_t* rows, uint16_t yStart,
                                             uint16_t numRows) {
  if (!rows || numRows == 0) return;
  enterGrayMode(bus);
  const uint8_t ramCmd = (plane == GrayPlane::Lsb) ? 0x10 : 0x13;
  bus.cmd(ramCmd);
  // rows are `numRows` contiguous logical rows; emit bottom-first to match
  // writeGrayPlane()'s gate mapping.
  for (int r = static_cast<int>(numRows) - 1; r >= 0; r--) {
    bus.data(rows + static_cast<uint32_t>(r) * _wb, _wb);
  }
  if (plane == GrayPlane::Lsb) _lsbValid = true;
}

void UC8279Driver::displayGray(EpdBus& bus, const uint8_t* fb, bool turnOff, const unsigned char* lut, bool factoryMode) {
  (void)fb;
  (void)lut;
  (void)factoryMode;
  if (!_lsbValid) return;  // nothing to show (no LSB plane written)
  loadLut4Gray(bus);       // 4-level waveform (⚠️ placeholder — calibrate)
  bus.cmd(0x12);           // DISPLAY_REFRESH
  bus.waitRefreshComplete("uc8279 gray");
  powerOff(bus);           // ⑦ pull BKLT low; e-paper holds the image
  _lsbValid = false;
  _inGrayMode = false;     // end the gray page; next page re-enters via copyGrayscaleLsb
}

void UC8279Driver::cleanupGrayscaleBuffers(EpdBus& bus, const uint8_t* bw) {
  (void)bus;
  if (!bw) return;

  _inGrayMode = false;
  _lsbValid = false;
}

PanelDriver& uc8279Driver() {
  static UC8279Driver instance;
  return instance;
}

}  // namespace freeink
