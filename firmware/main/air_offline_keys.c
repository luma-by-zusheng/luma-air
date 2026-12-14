#include "air_offline_keys.h"
#include "air_offline.h"
#include "air_ha.h"
#include "air_mqtt.h"
#include "air_network.h"
#include "air_lock.h"
#include "air_led.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include <string.h>

typedef struct {
    char actions[AIR_HA_PROGRAM_CAP];unsigned key;
    air_key_gesture_t gesture;air_route_t route;
    uint32_t feedback,lock_epoch,revision;int64_t created;
} job_t;
static QueueHandle_t queue;
static TaskHandle_t worker_task;
bool air_offline_key_supported(unsigned key,air_key_gesture_t gesture)
{
    char actions[AIR_HA_PROGRAM_CAP];
    return air_offline_ready()&&air_ha_action_list(key,gesture,actions,sizeof(actions))&&
        strcmp(actions,"[]")&&air_offline_supports(actions);
}
static void worker(void *unused)
{
    (void)unused;job_t job;
    for(;;){
        if(xQueueReceive(queue,&job,portMAX_DELAY)!=pdTRUE)continue;
        if(air_lock_active()||job.lock_epoch!=air_lock_epoch()||job.revision!=air_ha_actions_revision()||
           job.route!=air_ha_route()||esp_timer_get_time()-job.created>3000000){
            air_led_finish(job.feedback,AIR_LED_RESULT_FAILED);air_network_work_end();continue;
        }
        air_offline_result_t result=air_offline_execute(job.actions,false);
        if(result==OFFLINE_NOT_HANDLED){
            /* The local executor guarantees that no write was sent. */
            bool sent=job.route==AIR_ROUTE_MQTT?air_mqtt_publish_key(job.key,job.gesture,job.feedback):
                air_ha_queue_key(job.key,job.gesture,job.feedback);
            if(!sent)air_led_finish(job.feedback,AIR_LED_RESULT_FAILED);
        }else air_led_finish(job.feedback,result==OFFLINE_CONFIRMED?AIR_LED_RESULT_CONFIRMED:
            result==OFFLINE_UNCERTAIN?AIR_LED_RESULT_UNCERTAIN:AIR_LED_RESULT_FAILED);
        memset(&job,0,sizeof(job));air_network_work_end();
    }
}
static bool ensure_offline_worker(void)
{
    if(worker_task)return true;
    if(!queue)return false;
    /* The worker retains a full action snapshot while parsing and executing
       the local scene, including nested JSON and miIO calls. */
    return xTaskCreate(worker,"auto_lan",6144,NULL,4,&worker_task)==pdPASS;
}
esp_err_t air_offline_keys_start(void)
{
    esp_err_t err=air_offline_init();if(err!=ESP_OK)return err;
    queue=xQueueCreate(1,sizeof(job_t));if(!queue)return ESP_ERR_NO_MEM;
    /* Lazy-create the 10 KiB worker only when an offline manifest is active so
       idle Mijia/HA devices retain full TLS heap headroom. */
    if(air_offline_ready()&&!ensure_offline_worker()){
        vQueueDelete(queue);queue=NULL;return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}
uint32_t air_offline_key_stack_free_min(void)
{
    return worker_task ? (uint32_t)uxTaskGetStackHighWaterMark(worker_task) : 0;
}
bool air_offline_queue_key(unsigned key,air_key_gesture_t gesture,uint32_t feedback,bool *queued)
{
    *queued=false;if(!queue||!air_offline_ready())return false;
    if(!ensure_offline_worker())return false;
    job_t job={.key=key,.gesture=gesture,.route=air_ha_route(),.feedback=feedback,
        .lock_epoch=air_lock_epoch(),.revision=air_ha_actions_revision(),.created=esp_timer_get_time()};
    if(!air_ha_action_list(key,gesture,job.actions,sizeof(job.actions))||!strcmp(job.actions,"[]")||!air_offline_supports(job.actions))return false;
    if(air_network_work_begin()){
        *queued=xQueueSend(queue,&job,0)==pdTRUE;if(!*queued)air_network_work_end();
    }
    memset(&job,0,sizeof(job));return true;
}
