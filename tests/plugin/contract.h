#ifndef TEST_CONTRACT_H_
#define TEST_CONTRACT_H_
#include <plugin/plugin_interface.h>
#ifdef __cplusplus
extern "C" {
#endif
const plugin_interface_t * counter_contract(void);
void counter_pause(void);
void counter_enter(void);
int counter_entered(void);
void counter_resume(void);
void counter_destroyed(void);
int counter_destructions(void);
int32_t counter_next(void * object);
#ifdef __cplusplus
}
#endif
#endif
