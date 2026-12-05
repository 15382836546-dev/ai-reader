#include "hyn_core.h"
#include "esp_log.h"
#define TAG "touch_core"

// ============================================================================
// [2026-12-03 e39p1_42_touch] 面板尺寸/轴向参数化
// 3.98"(env:e39p1_touch) 实测校准值 768/552/swap_xy=1 保持为默认 —— 未定义覆盖宏的
// env 行为与改动前逐字节一致; 4.2"(env:e39p1_42_touch) 经 build_flags 传
// -DHYN_PANEL_W=800 -DHYN_PANEL_H=480 覆盖。轴向 swap_xy 也留了覆盖口
// (-DHYN_SWAP_XY=0/1), 初值沿用 3.98" 的 1(同板族同数字化器朝向的经验假设),
// 待 4.2" 实机四角点按校准后回填(见 BoardConfig.h E39P1_42 触摸条目注释)。
// 两个宏的用途: plat_data.x/y_resolution 供驱动内 reverse_x/y 与固件升级路径
// fw_res_x/y(hyn_cst7xx.c:326) 使用; swap_xy 在 touch_int_handler 里对调 raw 轴。
// ============================================================================
#ifndef HYN_PANEL_W
#define HYN_PANEL_W 768   /* 面板物理横分辨率默认值 = 3.98" E39P1 实测 */
#endif
#ifndef HYN_PANEL_H
#define HYN_PANEL_H 552   /* 面板物理纵分辨率默认值 = 3.98" E39P1 实测 */
#endif
#ifndef HYN_SWAP_XY
#define HYN_SWAP_XY 1     /* raw 轴对调默认 = 3.98" 实测校准 2026-11-04 */
#endif

static struct hyn_ts_data *hyn_data = NULL;

void hyn_delay_ms(int cnt)
{
    vTaskDelay(cnt/portTICK_PERIOD_MS);
}

/**gpio ctl*/
int gpio_set_value(uint32_t gpio_id,bool vlue)
{
    gpio_set_level(gpio_id,vlue);
    return 0;
}   
bool gpio_get_value(uint32_t gpio_id) 
{
 return gpio_get_level(gpio_id);
}


static QueueHandle_t gpio_evt_queue = NULL;

// [监护重 init 并发保护 2026-11-05] 总线自愈监护(touch_bus_watchdog_task)重跑 tp_chip_init() 期间,
//   芯片 I2C 地址/内部状态正在切换; 此标记置 1 期间 touch_int_handler 丢弃 IRQ 读点, 防止
//   两个任务同时打 I2C(实证: 监护复活芯片后 INT 风暴 + 并发 init → touch_int_handler 栈
//   canary 崩溃, Guru Meditation Stack canary watchpoint triggered)。
static volatile int s_tp_reinit_busy = 0;

static void IRAM_ATTR gpio_isr_handler(void* arg)
{
    uint32_t gpio_num = (uint32_t) arg;
    xQueueSendFromISR(gpio_evt_queue, &gpio_num, NULL);
}

static void touch_int_handler(void* arg)
{
    uint32_t io_num;
    for(;;) {
        if(xQueueReceive(gpio_evt_queue, &io_num, portMAX_DELAY)) {
            int ret;
            hyn_data->hyn_irq_flg = 1;
            if (s_tp_reinit_busy) {
                continue;  // [并发保护] 监护任务正在重跑芯片 init, 本轮 IRQ 读点丢弃
            }
            if(hyn_data->work_mode < DIFF_MODE){
                ret = hyn_data->hyn_fuc_used->tp_report(); //读点

                for(u8 i=0; i< hyn_data->plat_data.max_touch_num; i++){   //根据配置修改坐标原点
                    if(hyn_data->plat_data.swap_xy){
                        u16 tmp = hyn_data->rp_buf.pos_info[i].pos_x;
                        hyn_data->rp_buf.pos_info[i].pos_x = hyn_data->rp_buf.pos_info[i].pos_y;
                        hyn_data->rp_buf.pos_info[i].pos_y = tmp;
                    }
                    if(hyn_data->plat_data.reverse_x)
                        hyn_data->rp_buf.pos_info[i].pos_x = hyn_data->plat_data.x_resolution-hyn_data->rp_buf.pos_info[i].pos_x;
                    if(hyn_data->plat_data.reverse_y)
                        hyn_data->rp_buf.pos_info[i].pos_y = hyn_data->plat_data.y_resolution-hyn_data->rp_buf.pos_info[i].pos_y;
                }
            }
        }
    }
}

// [总线自愈监护 v3 2026-11-05] —— 仅在 touch_init() 三次重试全失败后被拉起(见 touch_init 尾部)。
//
// 【作用】
//   ① 每 2s 对 MAIN(TOUCH_I2C_ADDR_MAIN, 正常模式)与 0x6A(boot 模式)各做一次 20ms 只读探测:
//      - t≈0ms  = 事务跑通(总线空闲, 解钳了);  t≈20ms = 吃满超时(总线仍被钳);
//      - 前 60s 每轮打日志(细粒度抓"总线解钳/芯片苏醒"的确切时刻), 之后每 30s 汇总。
//   ② 按探测结果分三路自动抢救(全部有日志):
//      - MAIN ACK  => 芯片在正常模式, 直接重跑 tp_chip_init();
//      - 仅 boot ACK => 芯片卡在 boot 模式(enter_boot 半程死掉的实锤), 先写 0xA006EE 退出
//        boot, 再探 MAIN, ACK 则重跑 tp_chip_init();
//      - 双地址沉默且总线空闲 => 芯片有电但固件没跑起来, 补一发 RST 脉冲(此时 VDD 已稳,
//        与 init 早期"电源未稳时的复位"不同), 300ms 后再探, ACK 则重跑 tp_chip_init()。
//   ③ 任何一路抢救成功(tp_chip_init 返回 0) => 本次开机触摸当场恢复, 无需静默重启。
// 【入参】arg: 未使用(创建时传 NULL)。
// 【返回值】无(FreeRTOS 任务, 结束后自行 vTaskDelete 退出; 总观察窗 10 分钟)。
// 【并发注】tp_chip_init() 会重写 hyn_data 内部状态, 与主循环 e39p1TouchPoll()/ISR 有
//   理论竞争, 但失败态下 rp_buf 本就无效, 最坏损失一帧脏数据, 诊断轮可接受。
static int watchdog_try_reinit(void)
{
    // 【作用】重跑当前芯片系列(cst7xx_fuc)的完整初始化(进 boot/读 checksum/对固件),
    //         成功路径内部会把 I2C 地址切回 MAIN; 返回 TRUE(0)=成功。
    s_tp_reinit_busy = 1;   // [并发保护] 屏蔽 touch_int_handler 的并发读点(见标记定义处)
    int r = hyn_data->hyn_fuc_used->tp_chip_init(hyn_data);
    s_tp_reinit_busy = 0;
    if (r == 0) {
        HYN_INFO("[watchdog] re-init OK — touch should work now (no reboot needed)");
    } else {
        HYN_ERROR("[watchdog] re-init failed (r=%d), keep watching", r);
    }
    return r;
}

static void touch_bus_watchdog_task(void *arg)
{
    (void)arg;
    int reinit_tries = 0;
    for (int i = 0; i < 300; i++) {                      // 300 轮 × 2s = 10 分钟观察窗
        vTaskDelay(pdMS_TO_TICKS(2000));
        int ack15 = -1, ack6a = -1;
        // 作用: 只读探测两地址(不改芯片状态); t≈0=总线空闲 / t≈20=吃满超时(总线被钳)
        // [2026-12-04] 地址字面量改宏: e39p1_42_touch 的 MAIN=0x2C, 3.98" 仍 0x15(hyn_cfg.h 切换)。
        int t15 = hyn_i2c_probe(TOUCH_I2C_ADDR_MAIN, 20, &ack15);
        int t6a = hyn_i2c_probe(TOUCH_I2C_ADDR_BOOT, 20, &ack6a);
        int elapsed = (i + 1) * 2;
        if (i < 30 || (i % 15) == 14) {                  // 前 60s 每轮打, 之后每 30s 汇总
            HYN_INFO("[watchdog] t+%3ds: 0x%02X=%s(t=%2dms) 0x%02X=%s(t=%2dms)", elapsed,
                     TOUCH_I2C_ADDR_MAIN, ack15 == 1 ? "ACK" : (ack15 == 0 ? "NAK" : "ERR"), t15,
                     TOUCH_I2C_ADDR_BOOT, ack6a == 1 ? "ACK" : (ack6a == 0 ? "NAK" : "ERR"), t6a);
        }
        if (t15 >= 15 || t6a >= 15) {
            continue;   // 总线被钳: 敲门已被诊断证伪, 只观察等它自己解钳(钳死态探测也无意义)
        }
        if (ack15 == 1) {
            HYN_INFO("[watchdog] chip ALIVE at 0x%02X (t=%dms) at t+%ds", TOUCH_I2C_ADDR_MAIN, t15, elapsed);
            if (reinit_tries < 3 && watchdog_try_reinit() == 0) {
                reinit_tries++;
                vTaskDelete(NULL);
                return;
            }
        } else if (ack6a == 1) {
            HYN_INFO("[watchdog] chip stuck in BOOT mode (0x6A ACK, t=%dms) at t+%ds", t6a, elapsed);
            if (reinit_tries < 3) {
                reinit_tries++;
                u8 dummy[4];
                // 作用: hyn_wr_reg 写 3 字节命令 0xA006EE, 让芯片退出 boot 模式回正常模式
                //       (与正常 init 流程 cst7xx_init 的 exit-boot 手法一致)
                hyn_wr_reg(hyn_data, 0xA006EE, 3, dummy, 0);
                vTaskDelay(pdMS_TO_TICKS(50));
                int t2 = hyn_i2c_probe(TOUCH_I2C_ADDR_MAIN, 20, &ack15);
                HYN_INFO("[watchdog] after exit-boot: MAIN(0x%02X) -> %s (t=%dms)",
                         TOUCH_I2C_ADDR_MAIN, ack15 == 1 ? "ACK" : "no-ACK", t2);
                if (ack15 == 1 && watchdog_try_reinit() == 0) {
                    vTaskDelete(NULL);
                    return;
                }
            }
        } else {
            // 双地址沉默且总线空闲: 芯片有电但固件没跑起来 -> 补一发 RST 脉冲再探
            gpio_set_value(hyn_data->plat_data.reset_gpio, 0);
            vTaskDelay(pdMS_TO_TICKS(10));               // RST# 低 10ms(标准复位宽度)
            gpio_set_value(hyn_data->plat_data.reset_gpio, 1);
            vTaskDelay(pdMS_TO_TICKS(300));              // 给 ROM 启动留 300ms
            int t3 = hyn_i2c_probe(TOUCH_I2C_ADDR_MAIN, 20, &ack15);
            if (i < 30 || (i % 15) == 14) {
                HYN_INFO("[watchdog] RST pulse fired: MAIN(0x%02X) -> %s (t=%dms)",
                         TOUCH_I2C_ADDR_MAIN, ack15 == 1 ? "ACK" : "no-ACK", t3);
            }
            if (ack15 == 1 && reinit_tries < 3 && watchdog_try_reinit() == 0) {
                reinit_tries++;
                vTaskDelete(NULL);
                return;
            }
        }
    }
    HYN_ERROR("[watchdog] gave up after 600s, chip never responded — GPIO21 wiring / TP VDD rail suspect");
    vTaskDelete(NULL);
}

void touch_init()
{
    int ret = 0;
    static struct hyn_ts_data ts_data;
    memset((void*)&ts_data,0,sizeof(ts_data));
    hyn_data = &ts_data;
	HYN_INFO(HYN_DRIVER_VERSION);
/*************************************************************/
//    handle            chip types
//&cst66xx_fuc,},   /*suport 36xx、35xx、66xx、68xx */
//&cst36xxes_fuc,}, /*suport 154es 3654es 3640es*/
//&cst3240_fuc,},   /*suport 3240 */
//&cst923xx_fuc,},   /*suport 9217、9220 、916e、9317、317q、3217 */
//&cst3xx_fuc,},    /*suport 340、348、328、128、140、148*/
//&cst7xx_fuc,},    /*suport 726、826、836u*/
//&cst8xxT_fuc,},   /*suport 816t、816d、820、08C*/
//&cst226se_fuc,}, /*suport 226se 8922*/
//&cst840u_fuc,},   /*suport 840u*/
//&cst76xx_fuc,},   /*suport 7864BG 7964BG HYT7864JL HYT7760BG HYT7760TR CST6960BG*/
/*************************************************************/
    hyn_data->hyn_fuc_used = &cst7xx_fuc;     /* CST826 */
    hyn_data->plat_data.max_touch_num = MAX_POINTS_REPORT;
    // [2026-12-03 e39p1_42_touch] 768/552/swap_xy=1 → 宏 HYN_PANEL_W/H/HYN_SWAP_XY(默认值不变,
    //   env:e39p1_42_touch 经 build_flags 覆盖为 800/480; 见本文件顶部的参数化说明块)。
    hyn_data->plat_data.x_resolution = HYN_PANEL_W;  // 面板物理横分辨率, 供 reverse_x 与固件升级路径 fw_res_x(hyn_cst7xx.c:326) 使用
    hyn_data->plat_data.y_resolution = HYN_PANEL_H;   // 面板物理纵分辨率, 供 reverse_y 与 fw_res_y 使用
    // 【实测校准 2026-11-04(3.98"), 四角点按】固件竖屏使用(GfxRenderer orientation=Portrait 默认值, 全仓无 setOrientation)。
    // CST826 V11 raw 帧: x=竖持横轴(0..551, 左→右)、y=竖持纵轴(0..767, 上→下)。tapToLogical 的 Portrait 约定
    // 要求喂入 phyX=沿768维/phyY=沿552维 → swap_xy=1 把 raw 对调成 rp_buf.x=纵轴0..767 / y=横轴0..551, 正好满足;
    // 横轴原点差 180°(Portrait 原点在竖持右上角)由 BoardConfig 的 flipY=true 补, 驱动侧 reverse 保持 0。
    // 【2026-12-03 e39p1_42_touch】4.2" 初值沿用 swap_xy=1(同板族朝向假设, 待实机四角校准; 覆盖口 -DHYN_SWAP_XY)。
    hyn_data->plat_data.swap_xy = HYN_SWAP_XY;
    hyn_data->plat_data.reverse_x = 0;
    hyn_data->plat_data.reverse_y = 0;

    hyn_data->plat_data.irq_gpio = TOUCH_PIN_INT;
    hyn_data->plat_data.reset_gpio = TOUCH_PIN_RST;

    //配置rst 脚为push-pull输出模式，输出1
    gpio_config_t io_conf = {};
    io_conf.intr_type = GPIO_INTR_DISABLE;
    io_conf.mode = GPIO_MODE_OUTPUT;
    io_conf.pin_bit_mask = (1UL<<hyn_data->plat_data.reset_gpio);
    io_conf.pull_down_en = 0;
    io_conf.pull_up_en = 0;
    gpio_config(&io_conf);
    gpio_set_value(hyn_data->plat_data.reset_gpio, 1);

    //初始化I2c master ,配置速率、master addr
    hyn_i2c_init(TOUCH_I2C_SDA, TOUCH_I2C_SCL);

    //触摸芯片初始化
    // [深睡唤醒修复 2026-11-04] 深睡前 PowerManager 把 TP_RST(GPIO21)/TP_INT(GPIO18)/触摸 I2C
    //   (引脚见 hyn_cfg.h: 4.2"=GPIO3/2, 3.98"=GPIO47/48)
    //   拉低并 hold 穿透深度睡眠; 唤醒开机时 gpio.begin() 释放 hold, 芯片才从复位态开始启动(需数百 ms)。
    //   而 cst7xx_enter_boot() 每次复位后只等 5..13ms 就探测 boot 地址, t>=15 即放弃(总窗口 ~23ms),
    //   唤醒后芯片尚在启动中 → 首次 tp_chip_init 必 NAK → 旧逻辑直接放弃, 本次开机触摸全程失效
    //   (日志表现: "touch chip NOT found (fw_project_id=0x0000, I2c NAk)")。
    //   修复: 失败后做硬复位脉冲(RST 低 10ms → 高)并等 200ms 让芯片完成启动, 再重试, 共 3 次机会。
    //   冷启动场景芯片早已就绪, 第 1 次即成功, 不增加启动耗时; 仅真缺触摸芯片的板型多花 ~0.7s。
    //   返回值语义: hyn_core.h TRUE=0(成功) / FALSE=-1(失败), 与原 if(ret) 判错一致。
    {
        int attempt;
        for (attempt = 0; attempt < 3; attempt++) {
            // 作用: 调当前芯片系列(cst7xx_fuc)的初始化: 进 boot 模式对暗号 → 读 checksum/tpinfo →
            //       判定是否需要重灌固件(need_updata_fw 由 HYN_POWER_ON_UPDATA 分支在后面统一处理)。
            //       返回 TRUE(0)=芯片应答正常; FALSE(-1)=enter_boot 阶段 I2C NAK(芯片未就绪/缺失)。
            ret = hyn_data->hyn_fuc_used->tp_chip_init(hyn_data);
            if (ret == 0) {
                break;
            }
            HYN_ERROR("chip init NAK (attempt %d/3), hard-reset + 200ms boot wait then retry", attempt + 1);
            // 硬复位脉冲: RST# 低 10ms(芯片进复位) → 高(释放), 再等 200ms 让其从 ROM 完成启动。
            // 每次重试都是全新复位, 避免上一次 enter_boot 半途失败把芯片留在异常的 boot 态。
            gpio_set_value(hyn_data->plat_data.reset_gpio, 0);
            mdelay(10);
            gpio_set_value(hyn_data->plat_data.reset_gpio, 1);
            mdelay(200);
        }
        if(ret){
            HYN_ERROR("I2c NAk");
            //return;
        }
    }
    // [诊断 2026-11-05, 用户方案3] 三次尝试全失败后的只读体检 —— 不改变任何流程/状态:
    //   ① 打印 4 个关键 GPIO 实际电平(SDA/SCL/INT/RST, 引脚号动态打印, 随 hyn_cfg.h 宏走);
    //   ② RST 脉冲前/后, 对 MAIN(hyn_cfg.h 正常模式地址)与 0x6A(boot 地址)各做 20ms 短超时探测:
    //      - RST 若真接通: 脉冲后应出现"短窗无应答(芯片在复位) -> ~100-200ms 恢复应答"时间线;
    //      - 脉冲前后无任何差异 => GPIO21 与芯片复位脚之间断路/错网络(排除/坐实接线怀疑);
    //      - 0x6A 应答而 MAIN 不应答 => 芯片卡在 boot 模式(enter_boot 半程死掉的直接证据);
    //      - 两地址都无应答且耗时≈20ms => 总线被钳死(非简单 NAK), 结合①的电平定位拖线者。
    //   探测为 1 字节只读(见 hyn_i2c_probe), 失败路径才执行, 总耗时 ~0.5s。
    //   [守卫修正 2026-11-05] 此前漏包 if(ret), 成功 boot 也会跑诊断(0.5s + 一次多余 RST
    //   脉冲把刚 init 好的芯片复位); 现限定仅失败路径执行。成功 boot 的健康参照已留存:
    //   SDA/SCL/INT 全高、探测 t=0ms、0x15 ACK、RST 后 30ms 恢复应答。
    if (ret != 0) {
        // [2026-12-04 引脚动态打印] 引脚号跟 hyn_cfg.h 宏走(4.2"=3/2, 3.98"=47/48), 避免日志文本与实际配置脱节。
        HYN_INFO("[diag] pins: SDA(%d)=%d SCL(%d)=%d INT(18)=%d RST(21)=%d",
                 (int)TOUCH_I2C_SDA, gpio_get_level(TOUCH_I2C_SDA),
                 (int)TOUCH_I2C_SCL, gpio_get_level(TOUCH_I2C_SCL),
                 gpio_get_level(TOUCH_PIN_INT), gpio_get_level(TOUCH_PIN_RST));
        // 注意: 上一版 RST 为纯 OUTPUT(输入缓冲关闭), gpio_get_level 恒读 0 不可信;
        //       v2 已改为 输出+输入回读(见下), 本行 RST 读数仍属"配置前"快照, 仅看 SDA/SCL/INT。
        //       GPIO21 是否真接芯片复位脚, 以下面 RST-LOW/RST-HIGH 窗口与脉冲前后时间线为准。
        int ack = 0;
        int t15 = hyn_i2c_probe(TOUCH_I2C_ADDR_MAIN, 20, &ack);  // 作用: 探正常模式地址(基线)
        HYN_INFO("[diag] pre-RST : MAIN(0x%02X) -> %s (t=%dms)", TOUCH_I2C_ADDR_MAIN, ack == 1 ? "ACK" : "no-ACK", t15);
        int t6a = hyn_i2c_probe(TOUCH_I2C_ADDR_BOOT, 20, &ack);  // 作用: 探 boot 模式地址 0x6A(基线)
        HYN_INFO("[diag] pre-RST : 0x6A -> %s (t=%dms)", ack == 1 ? "ACK" : "no-ACK", t6a);
        // [diag v2 2026-11-05] 关键新增: 复位"保持期"探测 —— 唯一能区分三个候选根因的实验:
        //   钳线者若是芯片的挂死状态机且 RST 真接通: RST# 拉低期间芯片整体复位,
        //   它对 SDA/SCL 的钳制应立刻消失 -> RST-LOW 窗口里 SDA/SCL 弹回 1、事务瞬间跑通(t<5ms);
        //   RST-LOW 窗口毫无变化 -> 只剩两个候选: GPIO21 没接到芯片复位脚(断路/错网络),
        //   或芯片 VDD 掉电(ESD 保护二极管把总线钳到 0V, 复位脚自然也无效)。
        // 作用: gpio_set_direction 把 RST 切为 输出+输入 回读模式, 打开输入缓冲,
        //       使 gpio_get_level 反映真实 pad 电平(纯 OUTPUT 模式读数不可信)。
        gpio_set_direction(hyn_data->plat_data.reset_gpio, GPIO_MODE_INPUT_OUTPUT);
        // 作用: 硬复位脉冲(与重试路径同一手法): RST# 低 10ms -> 高, 芯片若接通则进复位重启
        gpio_set_value(hyn_data->plat_data.reset_gpio, 0);
        mdelay(10);                                // RST# 低保持 10ms, 与重试路径时序一致
        // —— 趁 RST# 仍为低(芯片应处于复位中): 读真实电平 + 探测一次 ——
        HYN_INFO("[diag] RST-LOW : SDA=%d SCL=%d INT=%d RST=%d",
                 gpio_get_level(TOUCH_I2C_SDA), gpio_get_level(TOUCH_I2C_SCL),
                 gpio_get_level(TOUCH_PIN_INT), gpio_get_level(TOUCH_PIN_RST));
        int tLow = hyn_i2c_probe(TOUCH_I2C_ADDR_MAIN, 20, &ack);  // 作用: 复位期间探测, 看 t<5ms(总线释放)还是 t≈20ms(仍钳死)
        HYN_INFO("[diag] RST-LOW : MAIN(0x%02X) -> %s (t=%dms)", TOUCH_I2C_ADDR_MAIN, ack == 1 ? "ACK" : "no-ACK", tLow);
        // 作用: 释放复位, 芯片从 ROM 开始启动
        gpio_set_value(hyn_data->plat_data.reset_gpio, 1);
        HYN_INFO("[diag] RST-HIGH: SDA=%d SCL=%d INT=%d RST=%d",   // 释放瞬间电平(芯片是否放开总线)
                 gpio_get_level(TOUCH_I2C_SDA), gpio_get_level(TOUCH_I2C_SCL),
                 gpio_get_level(TOUCH_PIN_INT), gpio_get_level(TOUCH_PIN_RST));
        int t1, t2, t3;
        mdelay(30);                                // 脉冲后 +30ms: 真复位时应仍无应答(启动中)
        t1 = hyn_i2c_probe(TOUCH_I2C_ADDR_MAIN, 20, &ack);
        HYN_INFO("[diag] post-RST +30ms : MAIN(0x%02X) -> %s (t=%dms)", TOUCH_I2C_ADDR_MAIN, ack == 1 ? "ACK" : "no-ACK", t1);
        mdelay(100);                               // +130ms: 真复位时多数已恢复应答
        t2 = hyn_i2c_probe(TOUCH_I2C_ADDR_MAIN, 20, &ack);
        HYN_INFO("[diag] post-RST +130ms: MAIN(0x%02X) -> %s (t=%dms)", TOUCH_I2C_ADDR_MAIN, ack == 1 ? "ACK" : "no-ACK", t2);
        mdelay(200);                               // +330ms: 真复位时必然已恢复
        t3 = hyn_i2c_probe(TOUCH_I2C_ADDR_MAIN, 20, &ack);
        HYN_INFO("[diag] post-RST +330ms: MAIN(0x%02X) -> %s (t=%dms)", TOUCH_I2C_ADDR_MAIN, ack == 1 ? "ACK" : "no-ACK", t3);
        // [全地址扫描 2026-12-03 e39p1_42_touch] 4.2" 疑点取证: 屏玻璃换了(SE0450NQW03),
        //   触摸 IC 的引脚/地址/家族全部未经实证(仓库里 4.2" 历史上是纯显示移植, 无触摸参考)。
        //   本次日志特征: 0x15/0x6A 双 no-ACK 且 t=0ms(事务瞬间 NAK, 总线未钳死, 对比钳死
        //   应 t≈20ms) => 芯片"不在总线上"而非"病在总线上"。全地址扫一遍(0x08..0x77,
        //   每地址 20ms 超时, 全 NAK 最坏 ~1.4s)一次开机直接回答"总线上到底有谁":
        //     - 全 NAK => TP 无电(VDD 轨不对)/引脚不对(FPC 引脚序与 3.98" 不同)/没装触摸;
        //     - 某地址 ACK => 对照地址表定位芯片家族再换驱动: GT911=0x5D(alt 0x14),
        //       FocalTech FT5x36/FT6x36=0x38, Hynitron CST=0x15, 且首字节常能读出器件 ID。
        //   仅失败路径执行(与上方 RST-窗口诊断同一守卫), 成功 boot 不跑、零开销。
        HYN_INFO("[diag] I2C bus scan (bus1 SDA=%d SCL=%d): probing 0x08..0x77 ...",
                 (int)TOUCH_I2C_SDA, (int)TOUCH_I2C_SCL);
        for (u8 addr = 0x08; addr <= 0x77; addr++) {
            int tScan = hyn_i2c_probe(addr, 20, &ack);
            if (ack == 1) {
                // ACK 到谁就打谁: 0x15=Hynitron 正常态 / 0x6A=Hynitron boot 态已单探过,
                // 其余命中地址对照上面注释里的地址表判家族。
                HYN_INFO("[diag] SCAN hit: 0x%02X ACK (t=%dms)  <-- device on bus!", addr, tScan);
            }
        }
        HYN_INFO("[diag] I2C bus scan done (0x08..0x77), hits listed above if any");
        (void)t15; (void)t6a; (void)tLow; (void)t1; (void)t2; (void)t3;
    }
    // [总线自愈监护 2026-11-05] 三次重试全失败后拉起观察任务: 每 2s 探 MAIN 地址, 量恢复时间常数,
    //   ACK 即自动重跑 tp_chip_init() —— 成功则本开机触摸当场恢复, 不再依赖"静默重启救场"。
    //   判读: 观察窗内出现 ACK => 芯片有电、FSM 自愈(候选2坐实); 600s 永不恢复 => GPIO21
    //   接线/TP VDD 嫌疑升级(候选1), 需万用表上板确认。
    if (ret != 0) {
        // 作用: xTaskCreate 创建监护任务, 栈 3072B 为运行时堆分配, 静态 DRAM 零增量
        xTaskCreate(touch_bus_watchdog_task, "tp_bus_watchdog", 3072, NULL, 5, NULL);
    }
    HYN_INFO("IC_info fw_project_id:%04x ictype:%04x fw_ver:%x"\
					,hyn_data->hw_info.fw_project_id,hyn_data->hw_info.fw_chip_type,hyn_data->hw_info.fw_ver);

#if HYN_POWER_ON_UPDATA
    if(ts_data.need_updata_fw){
        hyn_data->fw_file_name[0] = 0; //use .h to updata
        hyn_data->hyn_fuc_used->tp_updata_fw(hyn_data->fw_updata_addr,hyn_data->fw_updata_len);
    }
 #endif

    //配置 int脚为 输入pull up，开启gpio 下降沿中断
    io_conf.intr_type = GPIO_INTR_NEGEDGE;
    io_conf.pin_bit_mask = (1UL<<hyn_data->plat_data.irq_gpio);
    io_conf.mode = GPIO_MODE_INPUT;
    io_conf.pull_up_en = 1;
    gpio_config(&io_conf);
    //create a queue to handle gpio event from isr
    gpio_evt_queue = xQueueCreate(10, sizeof(uint32_t));
    //start gpio task
    // [栈加大 2026-11-05] 2048 -> 4096: 实证 2048 边界不够 —— 监护复活芯片后 INT 风暴 +
    //   并发 init 场景下 touch_int_handler 触发 Stack canary watchpoint 崩溃(panic log 钉死)。
    xTaskCreate(touch_int_handler, "touch_int_handler", 4096, NULL, 10, NULL);
    // 注: GPIO 中断服务由 main.cpp:1001 在 setup 早期统一安装
    //   (gpio_install_isr_service(0))，本驱动并入主工程后【不再重复安装】
    //   —— 重复安装仅返回 ESP_ERR_INVALID_STATE（无害但多余）。
    // hook isr handler for specific gpio pin
    gpio_isr_handler_add(hyn_data->plat_data.irq_gpio, gpio_isr_handler, (void*) hyn_data->plat_data.irq_gpio);
    ESP_LOGI(TAG, "touch_init() DONE");
}

struct hyn_ts_data *touch_get_data(void)
{
    return hyn_data;
}

