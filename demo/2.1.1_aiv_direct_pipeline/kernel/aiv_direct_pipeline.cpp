/**
 * AIV kernel 编译单元。
 *
 * Ascend C 的 kernel 必须编译成独立的 .o 目标文件（不是 .so），
 * 由 host 用 aclrtBinaryLoadFromFile 加载后取函数句柄下发。
 *
 * 这里只做一件事：把 header 里的 kernel 定义编进本编译单元。
 * 真正的实现全部在 aiv_direct_pipeline.h。
 */

#include "aiv_direct_pipeline.h"
