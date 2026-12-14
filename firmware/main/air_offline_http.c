#include "air_offline_http.h"
#include "air_offline.h"
#include <stdlib.h>
#include <string.h>

esp_err_t air_offline_http_get(httpd_req_t *r)
{
    cJSON *j=air_offline_status();char *text=j?cJSON_PrintUnformatted(j):NULL;cJSON_Delete(j);
    if(!text)return httpd_resp_send_err(r,HTTPD_500_INTERNAL_SERVER_ERROR,"memory");
    httpd_resp_set_hdr(r,"Cache-Control","no-store");httpd_resp_set_type(r,"application/json");
    esp_err_t err=httpd_resp_sendstr(r,text);cJSON_free(text);return err;
}
esp_err_t air_offline_http_post(httpd_req_t *r)
{
    if(!r->content_len||r->content_len>8192)return httpd_resp_send_err(r,HTTPD_400_BAD_REQUEST,"manifest_size");
    char *raw=malloc(r->content_len+1);if(!raw)return httpd_resp_send_err(r,HTTPD_500_INTERNAL_SERVER_ERROR,"memory");
    unsigned pos=0,timeouts=0;
    while(pos<r->content_len){int n=httpd_req_recv(r,raw+pos,r->content_len-pos);
        if(n==HTTPD_SOCK_ERR_TIMEOUT&&++timeouts<3)continue;
        if(n<=0){memset(raw,0,r->content_len+1);free(raw);return httpd_resp_send_err(r,HTTPD_400_BAD_REQUEST,"transfer_failed");}pos+=(unsigned)n;
    }
    raw[pos]=0;cJSON *j=cJSON_ParseWithLength(raw,pos+1);memset(raw,0,pos+1);free(raw);
    const char *error=NULL;const cJSON *operation=cJSON_GetObjectItemCaseSensitive(j,"operation");
    if(!cJSON_IsObject(j))error="invalid_json";
    else if(cJSON_IsString(operation)){
        bool write=!strcmp(operation->valuestring,"execute");char confirm[16];
        if(strcmp(operation->valuestring,"probe")&&!write)error="invalid_operation";
        else if(write&&(httpd_req_get_hdr_value_str(r,"X-Luma-Confirm",confirm,sizeof(confirm))!=ESP_OK||strcmp(confirm,"execute")))error="confirmation_required";
        else {
            char *actions=cJSON_PrintUnformatted(cJSON_GetObjectItemCaseSensitive(j,"actions"));
            if(!actions)error="invalid_actions";
            else {air_offline_result_t result=air_offline_execute(actions,!write);cJSON_free(actions);
                if(result==OFFLINE_NOT_HANDLED)error="not_handled_no_writes";
                else if(result==OFFLINE_UNCERTAIN)error="partial_or_unconfirmed_do_not_replay";
                else if(result==OFFLINE_BUSY)error="busy";}
        }
    }else error=air_offline_save(j);
    cJSON_Delete(j);
    if(error)return httpd_resp_send_err(r,HTTPD_400_BAD_REQUEST,error);
    return air_offline_http_get(r);
}
