#ifndef GTS7L_SHUTDOWN_H
#define GTS7L_SHUTDOWN_H

// 谁要求做最后一步：reboot 走完了各个阶段；过了期限仍没有走完；测试的定时重启，下次开机仍进 recovery
enum finish_by { FINISH_SYSTEM, FINISH_LIMIT, FINISH_TEST };

// 关机或重启的最后一步，不再返回。type 是 kPEHaltCPU 或 kPERestartCPU
extern "C" int gts7l_finish (unsigned type, enum finish_by by);
#endif
