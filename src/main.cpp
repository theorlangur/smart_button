/*
 * Copyright (c) 2023, Meta
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define FORCE_FMT
#define PRINTF_FUNC(...) printk(__VA_ARGS__)

#include <zephyr/kernel.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/settings/settings.h>
#include <zephyr/input/input.h>

#include <ram_pwrdn.h>

/**********************************************************************/
/* Zigbee                                                             */
/**********************************************************************/
#include <nrfzbmcpp/zbm.hpp>
#include "zb/zb_mem_cfg.hpp"
#include <nrfzbmcpp/zcl/zbm_zcl_basic.hpp>
#include <nrfzbmcpp/zcl/zbm_zcl_on_off.hpp>
#include <nrfzbmcpp/zcl/zbm_zcl_power_config.hpp>
#include <nrfzbmcpp/zcl/zbm_zcl_power_config_tools.hpp>
#include <nrfzbmcpp/zcl/zbm_zcl_poll_ctrl.hpp>

using namespace zbm::zcl::literals;

constexpr bool kDebug = false;

constexpr uint32_t kKeepAliveTimeout = 1000*60*80;//80min
//constexpr zb_time_t kWakeUpDurationMS = 8 * 1000;

constexpr auto kInitialCheckInInterval = 60_min_to_qs;
constexpr auto kInitialLongPollInterval = 70_min_to_qs;//this has to be big in order for the device not to perform permanent parent requests
constexpr zb_time_t kWakeUpLongPoll = 250;
constexpr zb_time_t kTurboPoll = 10000;
constexpr zb_time_t kWakeWindowDurationTicks  = ZB_MILLISECONDS_TO_BEACON_INTERVAL(10000);

constexpr auto EP1_CLICK = INPUT_KEY_A;
constexpr auto EP2_CLICK = INPUT_KEY_X;

constexpr auto ZB_WAKEUP = INPUT_KEY_A;
constexpr auto ZB_FACTORY_RESET = INPUT_KEY_X;


/**********************************************************************/
/* Zigbee Declarations and Definitions                                */
/**********************************************************************/
static bool g_ZigbeeReady = false;

/* Manufacturer name (32 bytes). */
#define INIT_BASIC_MANUF_NAME      "SFINAE"

/* Model number assigned by manufacturer (32-bytes long string). */
#define INIT_BASIC_MODEL_ID        "SmartButton"


/* Device endpoint, used to receive light controlling commands. */
constexpr int8_t kTX_POWER = 7;
constexpr uint8_t kEP = 1;
constexpr uint8_t kAUX_EP = 2;
constexpr uint16_t kDEV_ID = 0xCAAD;


struct ep1_t
{
    zbm::zcl::basic_names_t basic_attr;
    zbm::zcl::on_off_client_t on_off_client;
    zbm::zcl::power_cfg_battery_info_t battery_info;
    zbm::zcl::poll_ctrl_auto_t poll_ctrl;
};

struct ep2_t
{
    zbm::zcl::on_off_client_t on_off_client;
};

struct device_ctx_t
{
    [[=zbm::ep_a{.ep = kEP, .dev_id=kDEV_ID, .dev_ver=1}]]
    ep1_t ep1;
    [[=zbm::ep_a{.ep = kAUX_EP, .dev_id=kDEV_ID, .dev_ver=1}]]
    ep2_t ep2;
};

//attribute shortcuts for template arguments
constexpr auto kCmdToggle  = ^^zbm::zcl::on_off_client_t::toggle;

/* Zigbee device application context storage. */
static constinit device_ctx_t dev_ctx = zbm::const_init_device<device_ctx_t
{
    .ep1={
	.basic_attr = {
	    {
		.zcl_version = ZB_ZCL_VERSION,
		.power_source = zbm::zcl::basic_min_t::PowerSource::Battery,
	    },
	    /*.manufacturer =*/ INIT_BASIC_MANUF_NAME,
	    /*.model =*/ INIT_BASIC_MODEL_ID,
	},
	.poll_ctrl = {
	    {//basic-auto
		{//basic
		    .check_in_interval = kInitialCheckInInterval,
		    .long_poll_interval = kInitialLongPollInterval
		}
	    }
	}
    },
    .ep2={
    }
}
>{}
;

using zbm_dev_t = zbm::device_full_t<^^dev_ctx>;
constinit static zbm_dev_t zb_ctx{};

//a shortcut for a convenient access
constinit static auto &zb_ep = zb_ctx.ep<kEP>();
constinit static auto &zb_ep_aux = zb_ctx.ep<kAUX_EP>();

/**********************************************************************/
/* Device defines                                                     */
/**********************************************************************/
//template<size_t N>
//auto as_print_dest(zbm::str_t<N> &str)
//{
//    return tools::BufferFormatter(str.name + 1, str.capacity());
//}

#define DT_SPEC_AND_COMMA(node_id, prop, idx) \
	ADC_DT_SPEC_GET_BY_IDX(node_id, idx),

static const struct adc_dt_spec adc_channels[] = {
	DT_FOREACH_PROP_ELEM(DT_PATH(zephyr_user), io_channels,
			     DT_SPEC_AND_COMMA)
};

static constinit auto g_Battery = zbm::zcl::make_battery_measurements_block<{
    .maxBatteryVoltage = 3600,//mV
    .minBatteryVoltage = 800,//mV
    .with_regulators = false,
    .disconnect_adc = false
}>(zb_ep, adc_channels, nullptr);


void on_check_in(uint8_t)
{
    g_Battery.update();
}

void on_zigbee_start()
{
    printk("on_zigbee_start\r\n");
    g_ZigbeeReady = true;
    configure_poll_control<{.ep = kEP, .callback_on_check_in = on_check_in, .sleepy_end_device = true}>(dev_ctx.ep1.poll_ctrl);
    g_Battery.update();
}

/**@brief Zigbee stack event handler.
 *
 * @param[in]   bufid   Reference to the Zigbee stack buffer
 *                      used to pass signal.
 */
extern "C" void zboss_signal_handler(zb_bufid_t bufid)
{
        zb_zdo_app_signal_hdr_t *pHdr;
        auto signalId = zb_get_app_signal(bufid, &pHdr);

	auto ret = zbm::tpl_signal_handler<zb_ctx,
	    zbm::sig_handlers_t{ZB_BDB_SIGNAL_DEVICE_REBOOT, ^^on_zigbee_start},
	    zbm::sig_handlers_t{ZB_BDB_SIGNAL_STEERING, ^^on_zigbee_start},
	    zbm::sig_handlers_t{ZB_COMMON_SIGNAL_CAN_SLEEP, ^^zb_sleep_now}
	   >(bufid);
    const uint32_t LOCAL_ERR_CODE = (uint32_t) (-ret);	
    if (LOCAL_ERR_CODE != RET_OK) {				
	zb_osif_abort();				
    }							
}

void restore_long_poll_stop_turbo(uint8_t p)
{
    zb_zdo_pim_turbo_poll_continuous_leave(0);
    zb_zdo_pim_set_long_poll_interval(dev_ctx.ep1.poll_ctrl.long_poll_interval * 4 * 1000);
}

static void zb_button_input_cb(struct input_event *evt, void *user_data)
{
    printk("zb_button_input_cb: %d; val=%d\r\n", evt->code, evt->value);
    if (evt->sync == 0 || evt->value == 0) {
	return;
    }

    switch(evt->code)
    {
	case ZB_WAKEUP://short press
	    {
		if (!ZB_JOINED())
		    return;

		printk("start turbo poll for 10s\r\n");
		zigbee_schedule_callback([](uint8_t){ 
			zigbee_schedule_alarm_cancel(restore_long_poll_stop_turbo, ZB_ALARM_ALL_CB);
			zb_zdo_pim_set_long_poll_interval(kWakeUpLongPoll);
			zb_zdo_pim_start_turbo_poll_continuous(kTurboPoll);
			zigbee_schedule_alarm(restore_long_poll_stop_turbo, 0, kWakeWindowDurationTicks);
		}, 0);
	    }
	    break;
	case ZB_FACTORY_RESET://long press
	    {
		printk("factory reset\r\n");
		zigbee_schedule_callback(zb_bdb_reset_via_local_action,0);
	    }
	default:
	    break;
    }
}

static void main_button_input_cb(struct input_event *evt, void *user_data)
{
    printk("main_button_input_cb: %d; val=%d\r\n", evt->code, evt->value);
    if (evt->sync == 0 || evt->value == 0) {
	return;
    }

    switch(evt->code)
    {
	case EP1_CLICK://short press
	    printk("short press\r\n");
	    zigbee_schedule_callback([](uint8_t){ 
            zb_ep.send_cmd<kCmdToggle, {.response = false}>(); 
        },0);
	    break;
	case EP2_CLICK://long press
	    printk("long press\r\n");
	    zigbee_schedule_callback([](uint8_t){ zb_ep_aux.send_cmd<kCmdToggle, {.response = false}>(); },0);
	    break;
	default:
	    break;
    }
}

INPUT_CALLBACK_DEFINE(DEVICE_DT_GET(DT_NODELABEL(long_presses)), main_button_input_cb, NULL);
INPUT_CALLBACK_DEFINE(DEVICE_DT_GET(DT_NODELABEL(long_presses_zb)), zb_button_input_cb, NULL);

void on_dev_cb_error(int err)
{
    printk("on_dev_cb_error: %d\r\n", err);
}

int main(void)
{
    int err = settings_subsys_init();
    //zbm::g_GlobalErrorHandler = ultimate_zb_fail;

    g_Battery.setup();

    /* Register callback for handling ZCL commands. */
    auto dev_cb = zbm::tpl_device_cb<
	zbm::dev_cb_handlers_desc_t{ .error_handler = on_dev_cb_error }
    >;

    ZB_ZCL_REGISTER_DEVICE_CB(dev_cb);

    /* Register device context (endpoints). */
    ZB_AF_REGISTER_DEVICE_CTX(zb_ctx.device_context());

    err = settings_load();

    zb_set_ed_timeout(ED_AGING_TIMEOUT_128MIN);
    zb_set_keepalive_timeout(ZB_MILLISECONDS_TO_BEACON_INTERVAL(kKeepAliveTimeout));

    zigbee_configure_sleepy_behavior(true);
    power_down_unused_ram();

    zigbee_enable();

    printk("sleeping forever\r\n");
    while (1) {
	k_sleep(K_FOREVER);
    }

    return 0;
}
