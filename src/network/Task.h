// =====================================================================
// 文件引入头文件及其提供的【宏 / 类型 / 函数】
//   <freertos/FreeRTOS.h> → BaseType_t、UBaseType_t、pdPASS、tskNO_AFFINITY
//   <freertos/task.h>     → TaskFunction_t、xTaskCreatePinnedToCore()、vTaskDelete()、TaskHandle_t
//   <functional>          → std::function(存 lambda 闭包,可捕获 this/局部变量)
//   <utility>             → std::forward(完美转发 lambda 右值引用)
//   <new>                 → std::nothrow(new 失败返回 nullptr 而非抛异常,适合嵌入式)
// =====================================================================
#pragma once

#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <functional>
#include <utility>
#include <new>

// Task —— FreeRTOS 任务的 C++ lambda 封装(隐藏静态跳板 + this 强转样板)
//
// 解决的问题: FreeRTOS 的 xTaskCreatePinnedToCore 要求任务入口是普通/静态函数,
// 不能直接传非静态成员函数,新手得手写 taskTrampoline 把 void* 强转回 this。
// 本封装把 lambda 存堆上、用静态跳板取回执行,调用端一行即可起任务。
class Task {
 public:
  // 【作用】用 lambda 起一个 FreeRTOS 后台任务。内部把 lambda 存堆上、用静态跳板取回执行,
  //         调用端无需再写 taskTrampoline / 强转 this,对新手友好。
  // 【入参】name=任务名(调试可见);
  //         f=lambda(可捕获 this/局部变量,其 operator() 内通常是
  //            while(running_) 死循环 + vTaskDelay 让出 CPU);
  //         stackWords=栈大小(单位:字,1 字=4 字节,如 2048 字=8KB);
  //         prio=优先级(默认 1,数字越大越优先抢占);
  //         core=绑核(默认 tskNO_AFFINITY 不绑;0/1 钉到指定 CPU 核);
  //         out=可选输出 TaskHandle_t 句柄,供 vTaskDelete() 删除任务。
  // 【返回值】bool —— true=创建成功(pdPASS); false=堆不足或内核对象分配失败。
  template <class F>
  static bool spawn(const char* name, F&& f, uint32_t stackWords,
                    UBaseType_t prio = 1, BaseType_t core = tskNO_AFFINITY,
                    TaskHandle_t* out = nullptr) {
    // 作用: 把 lambda 存堆上(可能捕获 this,无法按值塞进 void*),供跳板取回;失败返回 false
    auto* fn = new (std::nothrow) std::function<void()>(std::forward<F>(f));
    if (!fn) return false;
    // 作用: 静态跳板(无捕获 lambda 可隐式转函数指针)——把 void* 还原成 std::function* 并执行
    TaskFunction_t trampoline = [](void* p) {
      auto* fptr = static_cast<std::function<void()>*>(p);
      (*fptr)();            // 作用: 执行 lambda(已捕获 this,内部跑任务主体循环)
      delete fptr;          // 作用: lambda 正常跑完才释放闭包(被 vTaskDelete 强杀时此行不执行,单例单次泄漏可忽略)
      vTaskDelete(nullptr); // 作用: 任务主体退出后自删(释放 TCB+栈,把调度权交还)
    };
    // 作用: 创建 FreeRTOS 任务,参数传 fn 指针,成功返回 pdPASS → 转成 bool 返回
    // 运行示例: Task::spawn("NetMon", [this]{ taskLoop(); }, 2048, 1, 1, &taskHandle_)
    //          → 在核1起一个名为 NetMon、栈8KB、优先级1 的任务,跑 taskLoop()
    return xTaskCreatePinnedToCore(trampoline, name, stackWords,
                                   fn, prio, out, core) == pdPASS;
  }
};
