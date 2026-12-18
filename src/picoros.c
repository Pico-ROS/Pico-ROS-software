/*******************************************************************************
 * @file    picoros.c
 * @brief   Pico-ROS Core Implementation
 * @date    2025-May-27
 *
 * @details This file implements the core functionality of Pico-ROS, including
 *          node management, publisher/subscriber communication, and service
 *          server implementation.
 *
 * @copyright Copyright (c) 2025 Ubiquity Robotics
 *******************************************************************************/

/* Private includes ----------------------------------------------------------*/
#include <stddef.h>
#include <string.h>
#include <inttypes.h>
#include "picoros.h"

#ifdef PICOROS_DEBUG
    #include <stdio.h>
    #define _PR_LOG(...) printf(__VA_ARGS__)
#else
    #define _PR_LOG(...)
#endif
/* Private typedef -----------------------------------------------------------*/
/* Private define ------------------------------------------------------------*/
/* Private macro -------------------------------------------------------------*/
/* Private constants ---------------------------------------------------------*/
/* Private variables ---------------------------------------------------------*/
static z_owned_session_t s_wrapper;
/* Private function prototypes -----------------------------------------------*/
/* Private functions ---------------------------------------------------------*/
static void rmw_zenoh_gen_attachment_gid(rmw_attachment_t* attachment) {
    attachment->rmw_gid_size = RMW_GID_SIZE;
    for (int i = 0; i < RMW_GID_SIZE; i++) {
        attachment->rmw_gid[i] = z_random_u8();
    }
}

// Writes the session id as rmw_zenoh writes it in liveliness keyexprs: zenoh prints a zid
// as a little-endian 128-bit number in lowercase hex, without leading zeros. Printing the
// z_id_t bytes in array order reverses them, and the token names a session that does not
// exist. Writes 1 to 32 characters into out, without a terminator, and returns how many.
// No lookup table and no intermediate buffer: on AVR both would cost RAM.
static int put_session_zid(char* out) {
    z_id_t id = z_info_zid(z_session_loan(&s_wrapper));
    int n = 0;
    for (int i = 2 * (int)sizeof(id.id) - 1; i >= 0; i--) {
        uint8_t d = (id.id[i / 2] >> ((i & 1) * 4)) & 0x0f;
        if (n > 0 || d != 0 || i == 0) {
            out[n++] = (char)(d < 10 ? '0' + d : 'a' - 10 + d);
        }
    }
    return n;
}

// @ros2_lv/<domain_id>/<session_id>/<node_id>/<node_id>/<entity_kind>/<mangled_enclave>/<mangled_namespace>/<node_name>
static int rmw_zenoh_node_liveliness_keyexpr(picoros_node_t* node, char* keyexpr) {
#if USE_NODE_GUID == 1
    uint8_t* guid = node->guid;
#endif
    // "@ros2_lv/<domain_id>/" takes at most 20 chars and the id 32, well within KEYEXPR_SIZE
    int n = snprintf(keyexpr, KEYEXPR_SIZE, "@ros2_lv/%" PRIu32 "/", node->domain_id);
    if (n < 0) {
        return n;
    }
    n += put_session_zid(&keyexpr[n]);
    int ret = snprintf(&keyexpr[n], KEYEXPR_SIZE - n,
            "/"
#if USE_NODE_GUID == 1
            "%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x/%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x/"
#else
            "0/0/"
#endif
            "NN/%%/%%/%s",
#if USE_NODE_GUID == 1
            guid[0], guid[1], guid[2], guid[3],
            guid[4], guid[5], guid[6], guid[7],
            guid[8], guid[9], guid[10], guid[11],
            guid[12], guid[13], guid[14], guid[15],

            guid[0], guid[1], guid[2], guid[3],
            guid[4], guid[5], guid[6], guid[7],
            guid[8], guid[9], guid[10], guid[11],
            guid[12], guid[13], guid[14], guid[15],
#endif
            node->name
           );
    return ret < 0 ? ret : n + ret;
}

static int rmw_zenoh_topic_keyexpr(picoros_node_t* node, rmw_topic_t* topic, char* keyexpr) {
    return snprintf(keyexpr, KEYEXPR_SIZE, "%" PRIu32 "/%s/%s_/RIHS01_%s", node->domain_id, topic->name, topic->type,
                    topic->rihs_hash);
}

static int rmw_zenoh_service_keyexpr(picoros_node_t* node, rmw_topic_t* topic, char* keyexpr) {
    if (node->name == NULL){
        return snprintf(keyexpr, KEYEXPR_SIZE, "%" PRIu32 "/%s/%s_/RIHS01_%s", node->domain_id, topic->name,
                            topic->type, topic->rihs_hash);
    }
    else{
        return snprintf(keyexpr, KEYEXPR_SIZE, "%" PRIu32 "/%s/%s/%s_/RIHS01_%s", node->domain_id, node->name, topic->name,
                            topic->type, topic->rihs_hash);
    }
}

// QoS field of liveliness tokens, written as rmw_zenoh does: fields equal to the rmw_zenoh default
// (RELIABLE, VOLATILE, KEEP_LAST 42, infinite deadline and lifespan, AUTOMATIC liveliness) are left empty.
// <reliability>:<durability>:<history>,<depth>:<deadline s>,<ns>:<lifespan s>,<ns>:<liveliness>,<lease s>,<ns>
#define QOS_DEFAULT                 "::,:,:,:,,"
// Pico-ROS keeps no samples on either side: each put is sent at once, each sample is one callback.
#define QOS_KEEP_LAST_1             "::,1:,:,:,,"
#define QOS_BEST_EFFORT_KEEP_LAST_1 "2::,1:,:,:,,"
// rmw_zenoh declares RELIABLE + KEEP_ALL publishers with congestion control BLOCK, all others with DROP.
#define QOS_KEEP_ALL                "::2,:,:,:,,"
#define QOS_TRANSIENT_LOCAL_KEEP_LAST_1 ":1:,1:,:,:,,"

static const char* rmw_zenoh_publisher_qos(const z_publisher_options_t* opts) {
#ifdef Z_FEATURE_UNSTABLE_API
    if (opts->reliability == Z_RELIABILITY_BEST_EFFORT) {
        return QOS_BEST_EFFORT_KEEP_LAST_1;
    }
#endif
    if (opts->congestion_control == Z_CONGESTION_CONTROL_BLOCK) {
        return QOS_KEEP_ALL;
    }
    return QOS_KEEP_LAST_1;
}

// @ros2_lv/<domain_id>/<session_id>/<node_id>/<entity_id>/<entity_kind>/<mangled_enclave>/<mangled_namespace>/<node_name>/<mangled_qualified_name>/<type_name>/<type_hash>/<qos>
static int rmw_zenoh_topic_liveliness_keyexpr(picoros_node_t* node, rmw_topic_t* topic, char *keyexpr, const char *entity_str, const char *qos) {
#if USE_NODE_GUID == 1
    uint8_t* guid = node->guid;
#endif
    char topic_lv[TOPIC_MAX_NAME];
    topic_lv[TOPIC_MAX_NAME-1] = 0;
    char *str = &topic_lv[0];

    if (strcmp(entity_str, "SS") == 0 && node->name != NULL){
        // is service and node name is set
        snprintf(topic_lv, TOPIC_MAX_NAME-1, "%s/%s", node->name, topic->name);
    }
    else{
        strncpy(topic_lv, topic->name, TOPIC_MAX_NAME-1);
    }

    // replace / with %
    while (*str) {
        if (*str == '/') {
            *str = '%';
        }
        str++;
    }

    // "@ros2_lv/<domain_id>/" takes at most 20 chars and the id 32, well within KEYEXPR_SIZE
    int n = snprintf(keyexpr, KEYEXPR_SIZE, "@ros2_lv/%" PRIu32 "/", node->domain_id);
    if (n < 0) {
        return n;
    }
    n += put_session_zid(&keyexpr[n]);
    int ret = snprintf(&keyexpr[n], KEYEXPR_SIZE - n,
            "/"
#if USE_NODE_GUID == 1
            "%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x/11/%s/%%/%%/%s/%%%s/"
#else
            "0/11/%s/%%/%%/%s/%%%s/"
#endif
            "%s_/RIHS01_%s/%s",
#if USE_NODE_GUID == 1
            guid[0], guid[1], guid[2], guid[3],
            guid[4], guid[5], guid[6], guid[7],
            guid[8], guid[9], guid[10], guid[11],
            guid[12], guid[13], guid[14], guid[15],
#endif
            entity_str, node->name,
            topic_lv, topic->type, topic->rihs_hash, qos
               );

   return ret < 0 ? ret : n + ret;
}

static void sub_data_handler(z_loaned_sample_t *sample, void *ctx) {
    const z_loaned_bytes_t *b = z_sample_payload(sample);

    size_t raw_data_len = _z_bytes_len(b);
    if (raw_data_len == 0) {
        return;
    }
    uint8_t *raw_data = (uint8_t*)z_malloc(raw_data_len);
    if (raw_data == NULL) {
        _PR_LOG("Out of memory receiving a sample, dropped\n");
        return;
    }
    _z_bytes_to_buf(b, raw_data, raw_data_len);

    // Call user callback function if given:
    if (ctx != NULL) {
    	((picoros_sub_cb_t)ctx)(raw_data, raw_data_len);
    }
    z_free(raw_data);
}

static void queriable_data_handler(z_loaned_query_t *query, void *arg) {
    picoros_srv_server_t* srv = (picoros_srv_server_t*)arg;

    if (srv->user_callback == NULL){
        return;
    }

    const z_loaned_bytes_t *b = z_query_payload(query);
    size_t rx_data_len = _z_bytes_len(b);

    // get request data
    uint8_t* rx_data = (uint8_t*)z_malloc(rx_data_len);
    // z_malloc(0) may legitimately return NULL; only a non-empty request is
    // an allocation failure. Unanswered, the caller times out.
    if (rx_data == NULL && rx_data_len > 0) {
        _PR_LOG("Out of memory receiving a service request, not answered\n");
        return;
    }
    _z_bytes_to_buf(b, rx_data, rx_data_len);

    // process
    picoros_service_reply_t reply = srv->user_callback(srv, rx_data, rx_data_len);

    if (reply.data) {
        // move reply to zbytes
        z_owned_bytes_t reply_payload;
        z_bytes_copy_from_buf(&reply_payload, reply.data, reply.length);

        // Echo the request's sequence number and GID so rmw_zenoh clients can match the reply.
        // Stack copy: srv->attachment holds this server's GID; z_query_reply() sends synchronously.
        rmw_attachment_t tx = srv->attachment;
        tx.sequence_number = 1;
        const z_loaned_bytes_t *req_attachment = z_query_attachment(query);
        if (req_attachment != NULL) {
            size_t req_attachment_len = _z_bytes_len(req_attachment);
            if (req_attachment_len == sizeof(rmw_attachment_t)) {
                uint8_t req_attachment_buf[sizeof(rmw_attachment_t)];
                _z_bytes_to_buf(req_attachment, req_attachment_buf, req_attachment_len);
                picoros_reply_attachment_from_request(&tx, req_attachment_buf, req_attachment_len);
            }
        }
        tx.time = 1000000000 * z_clock_now().tv_sec + z_clock_now().tv_nsec;
        z_query_reply_options_t options;
        z_query_reply_options_default(&options);
        z_owned_bytes_t tx_attachment;
        z_bytes_from_static_buf(&tx_attachment, (uint8_t*)&tx, sizeof(tx));
        options.attachment = z_bytes_move(&tx_attachment);

        // send reply
        z_result_t res = z_query_reply(query, z_query_keyexpr(query), z_bytes_move(&reply_payload), &options);
        if (res != Z_OK) {
            _PR_LOG("Error sending service reply. Error:%d\n", res);
        }

        // cleanup
        z_bytes_drop(z_bytes_move(&reply_payload));
        if (reply.free_callback != NULL) {
            reply.free_callback(reply.data);
        }
    }
    z_free(rx_data);
}

static void queriable_drop_handler(void* arg) { _PR_LOG("Drop srv callback\n"); }

static void get_drop_handler(void* ctx){
    picoros_srv_client_t* client = (picoros_srv_client_t*)ctx;
    client->_in_progress = false;
    if(client->drop_callback != NULL){
        client->drop_callback(client);
    }
}

static void get_data_handler(z_loaned_reply_t *reply, void *ctx){
    if (ctx == NULL){
        return;
    }
    size_t raw_data_len = 0;
    uint8_t* raw_data  = 0;
    bool error = false;
    const z_loaned_sample_t* sample = 0;
    const z_loaned_bytes_t* payload = 0;
    const z_loaned_reply_err_t* err = 0;

    if (z_reply_is_ok(reply)) {
        sample = z_reply_ok(reply);
        payload = z_sample_payload(sample);
    }
    else {
        err = z_reply_err(reply);
        payload = z_reply_err_payload(err);
        error = true;
    }

    raw_data_len = _z_bytes_len(payload);
    if (raw_data_len == 0) {
        return;
    }
    raw_data = (uint8_t*)z_malloc(raw_data_len);
    if (raw_data == NULL) {
        _PR_LOG("Out of memory receiving a service reply, dropped\n");
        return;
    }
    _z_bytes_to_buf(payload, raw_data, raw_data_len);

    picoros_srv_client_t* client = (picoros_srv_client_t*)ctx;
    client->user_callback(client, raw_data, raw_data_len, error);
    z_free(raw_data);
}

/* Public functions ----------------------------------------------------------*/

picoros_res_t picoros_interface_init(picoros_interface_t* ifx) {
    z_result_t res = Z_OK;
    z_owned_config_t config;
    z_config_default(&config);

    _PR_LOG("Configuring Zenoh session...\r\n");
    zp_config_insert(z_config_loan_mut(&config), Z_CONFIG_MODE_KEY, ifx->mode);
    if (ifx->locator) {
        if (strcmp(ifx->mode, "client") == 0) {
            zp_config_insert(z_config_loan_mut(&config), Z_CONFIG_CONNECT_KEY, ifx->locator);
        }
        else {
            zp_config_insert(z_config_loan_mut(&config), Z_CONFIG_LISTEN_KEY, ifx->locator);
        }
    }

    z_open_options_t open_opts;
    z_open_options_default(&open_opts);
    #if Z_FEATURE_MULTI_THREAD == 1
        // zenoh-pico >= 1.9 runs read, lease and keep alive on one executor task started by z_open()
        open_opts.executor_task_attributes = ifx->executor_task_attributes;
    #endif

    _PR_LOG("Opening Zenoh session...\r\n");
    if ((res = z_open(&s_wrapper, z_config_move(&config), &open_opts)) != Z_OK) {
        _PR_LOG("Unable to open Zenoh session! Error:%d\n", res);
        return PICOROS_NOT_READY;
    }
    _PR_LOG("Zenoh setup finished!\r\n");

    // Start read and lease tasks for zenoh-pico
    if((res = zp_start_read_task(z_session_loan_mut(&s_wrapper), NULL)) != Z_OK
    || (res = zp_start_lease_task(z_session_loan_mut(&s_wrapper), NULL)) != Z_OK
    ){
        z_session_drop(z_session_move(&s_wrapper));
        _PR_LOG("Failed to start read/lease tasks! Error:%d\n", res);
        return PICOROS_ERROR;
    }
    #if Z_FEATURE_MULTI_THREAD == 0
        ifx->last_keepalive_time = z_clock_now();
    #endif

    return PICOROS_OK;
}

#if Z_FEATURE_MULTI_THREAD == 0
picoros_res_t picoros_single_threaded_loop(picoros_interface_t* ifx){
    z_result_t res = Z_OK;
    res = zp_read(z_session_loan(&s_wrapper), ifx->read_opts);
    if (res != Z_OK){
        _PR_LOG("Read task error:%d\n", res);
        return PICOROS_ERROR;
    }
    unsigned long elapsed_ms = z_clock_elapsed_ms(&ifx->last_keepalive_time);
    if (elapsed_ms >= (Z_TRANSPORT_LEASE / Z_TRANSPORT_LEASE_EXPIRE_FACTOR)) {
        ifx->last_keepalive_time = z_clock_now();
        res = zp_send_keep_alive(z_session_loan(&s_wrapper), ifx->keep_alive_opts);
        if (res != Z_OK){
            _PR_LOG("Keep alive task error:%d\n", res);
            return PICOROS_ERROR;
        }
        res = zp_send_join(z_session_loan(&s_wrapper), ifx->join_options);
        if (res != Z_OK){
            _PR_LOG("Join task error:%d\n", res);
            return PICOROS_ERROR;
        }
    }
    return PICOROS_OK;
}
#endif

bool picoros_interface_is_up(void) {
    return ( zp_read_task_is_running(z_session_loan(&s_wrapper))
    || zp_lease_task_is_running(z_session_loan(&s_wrapper)) );
}

void picoros_interface_close(void) {
    z_close(z_session_loan_mut(&s_wrapper), NULL);
    z_session_drop(z_session_move(&s_wrapper));
}

picoros_res_t picoros_node_init(picoros_node_t* node) {
    z_result_t res = Z_OK;
    char keyexpr[KEYEXPR_SIZE];

    rmw_zenoh_node_liveliness_keyexpr(node, keyexpr);
    z_view_keyexpr_t ke;

    z_view_keyexpr_from_str(&ke, keyexpr);

    if ((res = z_liveliness_declare_token(z_session_loan(&s_wrapper), &node->lv_token, z_view_keyexpr_loan(&ke), NULL)) != Z_OK) {
        _PR_LOG("Unable to declare node liveliness token! Error:%d\n", res);
        return PICOROS_ERROR;
    }
    return PICOROS_OK;
}

picoros_res_t picoros_node_drop(picoros_node_t* node) {
    z_liveliness_token_drop(z_liveliness_token_move(&node->lv_token));
    return PICOROS_OK;
}

picoros_res_t picoros_publisher_declare(picoros_node_t* node, picoros_publisher_t* pub) {
    z_view_keyexpr_t ke;
    z_result_t res = Z_OK;
    z_publisher_options_t *options = &pub->opts;
    char keyexpr[KEYEXPR_SIZE];
    if (pub->topic.type != NULL) {
        rmw_zenoh_topic_keyexpr(node, &pub->topic, keyexpr);
        z_view_keyexpr_from_str_unchecked(&ke, keyexpr);
    }
    else {
        z_view_keyexpr_from_str_unchecked(&ke, pub->topic.name);
    }

    rmw_zenoh_gen_attachment_gid(&pub->attachment);

    const char* qos = rmw_zenoh_publisher_qos(options);
#if Z_FEATURE_ADVANCED_PUBLICATION == 1
    if (pub->transient_local) {
        ze_advanced_publisher_options_t adv_options;
        ze_advanced_publisher_options_default(&adv_options);
        adv_options.publisher_options = *options;
        adv_options.cache.is_enabled = true;
        adv_options.cache.max_samples = 1;
        adv_options.publisher_detection = true;
        res = ze_declare_advanced_publisher(z_session_loan(&s_wrapper), &pub->zadv, z_view_keyexpr_loan(&ke), &adv_options);
        qos = QOS_TRANSIENT_LOCAL_KEEP_LAST_1;
    } else
#endif
    res = z_declare_publisher(z_session_loan(&s_wrapper), &pub->zpub, z_view_keyexpr_loan(&ke), options);
    if (res != Z_OK) {
        _PR_LOG("Unable to declare publisher! Error:%d\n", res);
        return PICOROS_ERROR;
    }

    if (pub->topic.type != NULL) {
        z_view_keyexpr_t ke2;
        rmw_zenoh_topic_liveliness_keyexpr(node, &pub->topic, keyexpr, "MP", qos);
        z_view_keyexpr_from_str(&ke2, keyexpr);

        if ((res = z_liveliness_declare_token(z_session_loan(&s_wrapper), &pub->lv_token, z_view_keyexpr_loan(&ke2), NULL)) != Z_OK) {
            _PR_LOG("Unable to declare publisher liveliness token! Error:%d\n", res);
            return PICOROS_ERROR;
        }
    }
    return PICOROS_OK;
}

// Publish to a topic
picoros_res_t picoros_publish(picoros_publisher_t* pub, uint8_t* payload, size_t len) {
    z_result_t res = Z_OK;
    z_publisher_put_options_t options;
    z_publisher_put_options_default(&options);

    pub->attachment.sequence_number++;
    pub->attachment.time = 1000000000 * z_clock_now().tv_sec + z_clock_now().tv_nsec;

    z_owned_bytes_t z_attachment;
    z_bytes_from_static_buf(&z_attachment, (uint8_t*)&pub->attachment, sizeof(rmw_attachment_t));

    options.attachment = z_bytes_move(&z_attachment);

    z_owned_bytes_t zbytes;
    z_bytes_from_static_buf(&zbytes, payload, len);

#if Z_FEATURE_ADVANCED_PUBLICATION == 1
    if (pub->transient_local) {
        ze_advanced_publisher_put_options_t adv_options;
        ze_advanced_publisher_put_options_default(&adv_options);
        adv_options.put_options = options;
        res = ze_advanced_publisher_put(ze_advanced_publisher_loan(&pub->zadv), z_bytes_move(&zbytes), &adv_options);
    } else
#endif
    res = z_publisher_put(z_publisher_loan(&pub->zpub), z_bytes_move(&zbytes), &options);
    if (res != Z_OK) {
        _PR_LOG("Unable to publish payload! Error:%d\n", res);
        return PICOROS_ERROR;
    }
    return PICOROS_OK;
}

picoros_res_t picoros_publisher_drop(picoros_publisher_t* pub) {
    z_liveliness_token_drop(z_liveliness_token_move(&pub->lv_token));
#if Z_FEATURE_ADVANCED_PUBLICATION == 1
    if (pub->transient_local) {
        return (ze_undeclare_advanced_publisher(ze_advanced_publisher_move(&pub->zadv)) == Z_OK) ? PICOROS_OK : PICOROS_ERROR;
    }
#endif
    return (z_undeclare_publisher(z_publisher_move(&pub->zpub)) == Z_OK) ? PICOROS_OK : PICOROS_ERROR;
}

// Subscribe to a topic
picoros_res_t picoros_subscriber_declare(picoros_node_t* node, picoros_subscriber_t* sub) {
    char keyexpr[KEYEXPR_SIZE];
    z_view_keyexpr_t ke;
    z_result_t res = Z_OK;
    if (sub->topic.type != NULL) {
        rmw_zenoh_topic_keyexpr(node, &sub->topic, keyexpr);
        z_view_keyexpr_from_str_unchecked(&ke, keyexpr);
    }
    else {
        z_view_keyexpr_from_str_unchecked(&ke, sub->topic.name);
    }

    z_owned_closure_sample_t callback;
    z_closure_sample(&callback, sub_data_handler, NULL, NULL);
    callback._val.context = sub->user_callback;

    if ((res = z_declare_subscriber(z_session_loan(&s_wrapper), &sub->zsub, z_view_keyexpr_loan(&ke),
                                    z_closure_sample_move(&callback), NULL)) != Z_OK) {
        _PR_LOG("Unable to declare subscriber! Error:%d\n", res);
        return PICOROS_ERROR;
    }

    if (sub->topic.type != NULL) {
        rmw_zenoh_topic_liveliness_keyexpr(node, &sub->topic, keyexpr, "MS", QOS_KEEP_LAST_1);
        z_view_keyexpr_from_str(&ke, keyexpr);
        if ((res = z_liveliness_declare_token(z_session_loan(&s_wrapper), &sub->lv_token, z_view_keyexpr_loan(&ke), NULL)) != Z_OK) {
            _PR_LOG("Unable to declare subscriber liveliness token! Error:%d\n", res);
            return PICOROS_ERROR;
        }
    }
    return PICOROS_OK;
}

picoros_res_t picoros_subscriber_drop(picoros_subscriber_t* sub) {
    z_liveliness_token_drop(z_liveliness_token_move(&sub->lv_token));
    return (z_undeclare_subscriber(z_subscriber_move(&sub->zsub)) == Z_OK) ? PICOROS_OK : PICOROS_ERROR;
}

picoros_res_t picoros_service_declare(picoros_node_t* node, picoros_srv_server_t* srv) {
    z_result_t res;
    char keyexpr[KEYEXPR_SIZE];

    z_view_keyexpr_t ke;
    if (srv->topic.type != NULL) {
        rmw_zenoh_service_keyexpr(node, &srv->topic, keyexpr);
        z_view_keyexpr_from_str_unchecked(&ke, keyexpr);
    }
    else {
        z_view_keyexpr_from_str_unchecked(&ke, srv->topic.name);
    }

    rmw_zenoh_gen_attachment_gid(&srv->attachment);

    z_queryable_options_t options = {};
    options.complete = true; // needed for rmw_zenoh

    z_owned_closure_query_t callback;
    z_closure_query(&callback, queriable_data_handler, queriable_drop_handler, srv);
    if ((res = z_declare_queryable(z_session_loan(&s_wrapper), &srv->zqable, z_view_keyexpr_loan(&ke),
                                   z_closure_query_move(&callback), &options)) != Z_OK) {
        _PR_LOG("Unable to declare service! Error:%d\n", res);
        return PICOROS_ERROR;
    }
    if (srv->topic.type != NULL) {
        z_view_keyexpr_t ke2;
        rmw_zenoh_topic_liveliness_keyexpr(node, &srv->topic, keyexpr, "SS", QOS_DEFAULT);
        z_view_keyexpr_from_str(&ke2, keyexpr);
        if ((res = z_liveliness_declare_token(z_session_loan(&s_wrapper), &srv->lv_token, z_view_keyexpr_loan(&ke2), NULL)) != Z_OK) {
            _PR_LOG("Unable to declare service liveliness token! Error:%d\n", res);
            return PICOROS_ERROR;
        }
    }
    return PICOROS_OK;
}

picoros_res_t picoros_service_drop(picoros_srv_server_t* serv) {
    z_liveliness_token_drop(z_liveliness_token_move(&serv->lv_token));
    return (z_undeclare_queryable(z_queryable_move(&serv->zqable)) == Z_OK) ? PICOROS_OK : PICOROS_ERROR;
}

picoros_res_t picoros_service_client_init(picoros_srv_client_t * client){
    if (client->_key_buf == NULL){
        client->_key_buf = z_malloc(KEYEXPR_SIZE);
        if (client->_key_buf == NULL) {
            return PICOROS_ERROR;
        }
    }
    // Generate key expressions
    if (client->topic.type != NULL) {
        picoros_node_t node = {
            .domain_id = client->node_domain_id,
            .name = client->node_name,
        };
        rmw_zenoh_service_keyexpr(&node, &client->topic, client->_key_buf);
        z_view_keyexpr_from_str_unchecked(&client->ke, client->_key_buf);
    }
    else {
        z_view_keyexpr_from_str_unchecked(&client->ke, client->topic.name);
    }
    return PICOROS_OK;
}


picoros_res_t picoros_service_call(picoros_srv_client_t * client, uint8_t* payload, size_t len){
    if (client == NULL) { return PICOROS_ERROR;}
    if (client->_in_progress) { return PICOROS_NOT_READY;}

    z_result_t res;

    // create key expression if not done before
    if (client->_key_buf == NULL){
        picoros_service_client_init(client);
    }

    // Default options
    z_get_options_t default_opts;
    z_get_options_default(&default_opts);
    z_get_options_t* opts = &default_opts;
    if (client->opts != NULL){
        opts = client->opts;
    }

    // Payload
    z_owned_bytes_t zbytes;
    z_bytes_copy_from_buf(&zbytes, payload, len);
    opts->payload = z_bytes_move(&zbytes);

    // RMW attachment
    rmw_attachment_t attachment = {
        .rmw_gid_size = RMW_GID_SIZE,
        .sequence_number = 1,
        .time = z_clock_now().tv_nsec,
    };
    z_owned_bytes_t tx_attachment;
    z_bytes_copy_from_buf(&tx_attachment, (uint8_t*)&attachment, sizeof(rmw_attachment_t));
    opts->attachment = z_bytes_move(&tx_attachment);

    // Closure
    z_owned_closure_reply_t callback = {
        ._val.call = get_data_handler,
        ._val.drop = get_drop_handler,
        ._val.context = client,
    };

    client->_in_progress = true;
    if ((res = z_get(z_session_loan(&s_wrapper), z_view_keyexpr_loan(&client->ke), "", z_closure_reply_move(&callback), opts)) != Z_OK) {
        _PR_LOG("Error calling %s service! Error:%d\n", client->topic.name, res);
        client->_in_progress = false;
        z_bytes_drop(opts->attachment);
        z_bytes_drop(opts->payload);
        return PICOROS_ERROR;
    }
    return PICOROS_OK;
}

bool picoros_service_call_in_progress(picoros_srv_client_t* client){
    return client->_in_progress;
}

picoros_res_t picoros_service_client_drop(picoros_srv_client_t* client) {
    z_free(client->_key_buf);
    client->_key_buf = NULL;
    return PICOROS_OK;
}
