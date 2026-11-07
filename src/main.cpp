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
#include <dk_buttons_and_leds.h>

#include <ram_pwrdn.h>

/**********************************************************************/
/* Zigbee                                                             */
/**********************************************************************/
#include <nrfzbmcpp/zbm.hpp>
#include "zb/zb_mem_cfg.hpp"
#include <nrfzbmcpp/zcl/zbm_zcl_basic.hpp>
#include <nrfzbmcpp/zcl/zbm_zcl_on_off.hpp>
#include <nrfzbmcpp/zcl/zbm_zcl_power_config.hpp>
#include <nrfzbmcpp/zcl/zbm_zcl_poll_ctrl.hpp>

using namespace zbm::zcl::literals;

constexpr bool kDebug = false;

constexpr uint32_t kKeepAliveTimeout = 1000*60*30;//30min
//constexpr zb_time_t kWakeUpDurationMS = 8 * 1000;

constexpr auto kInitialCheckInInterval = 30_min_to_qs;
constexpr auto kInitialLongPollInterval = 60_min_to_qs;//this has to be big in order for the device not to perform permanent parent requests

/**********************************************************************/
/* Zigbee Declarations and Definitions                                */
/**********************************************************************/
static bool g_ZigbeeReady = false;

/* Manufacturer name (32 bytes). */
#define INIT_BASIC_MANUF_NAME      "SFINAE"

/* Model number assigned by manufacturer (32-bytes long string). */
#define INIT_BASIC_MODEL_ID        "SmartButton"


/* Button used to enter the Bulb into the Identify mode. */
#define IDENTIFY_MODE_BUTTON            DK_BTN2_MSK

/* Button to start Factory Reset */
#define FACTORY_RESET_BUTTON IDENTIFY_MODE_BUTTON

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
constexpr auto kCmdOn  = ^^zbm::zcl::on_off_client_t::on;
constexpr auto kCmdOff = ^^zbm::zcl::on_off_client_t::off;

/* Zigbee device application context storage. */
static constinit device_ctx_t dev_ctx = zbm::const_init_device<device_ctx_t
{
    .ep1={
	.basic_attr = {
	    {
		.zcl_version = ZB_ZCL_VERSION,
		.power_source = zbm::zcl::basic_min_t::PowerSource::DC,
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

void on_zigbee_start()
{
    printk("on_zigbee_start\r\n");
    g_ZigbeeReady = true;
    configure_poll_control<{.ep = kEP, .callback_on_check_in = nullptr, .sleepy_end_device = true}>(dev_ctx.ep1.poll_ctrl);
}

/**@brief Zigbee stack event handler.
 *
 * @param[in]   bufid   Reference to the Zigbee stack buffer
 *                      used to pass signal.
 */
void zboss_signal_handler(zb_bufid_t bufid)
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

zbm::timer_ext_t<> g_FactoryResetDoneChecker;
/**@brief Callback for button events.
 *
 * @param[in]   button_state  Bitmask containing the state of the buttons.
 * @param[in]   has_changed   Bitmask containing buttons that have changed their state.
 */
static void button_changed(uint32_t button_state, uint32_t has_changed)
{
    if (FACTORY_RESET_BUTTON & has_changed) {
	if (FACTORY_RESET_BUTTON & button_state) {
	    /* Button changed its state to pressed */
	    auto r = g_FactoryResetDoneChecker.Setup([]{
		    if (was_factory_reset_done()) {
			/* The long press was for Factory Reset */
			return false;
		    }
		    return true;
	    }, 1000);
		//   if (r != RET_OK)
		//ultimate_timer_fail();
	} else {
	    /* Button changed its state to released */
	    if (!was_factory_reset_done()) {
		/* Button released before Factory Reset */
		g_FactoryResetDoneChecker.Cancel();
	    }
	}
	check_factory_reset_button(button_state, has_changed);
    }
}

void on_dev_cb_error(int err)
{
    printk("on_dev_cb_error: %d\r\n", err);
}

int main(void)
{
    int err = settings_subsys_init();
    //zbm::g_GlobalErrorHandler = ultimate_zb_fail;

    //configure button handler
    err = dk_buttons_init(button_changed);
    bool do_erase = (dk_get_buttons() & FACTORY_RESET_BUTTON) != 0;
    zigbee_erase_persistent_storage(do_erase);

    //assign a button for a factory reset procedure
    register_factory_reset_button(FACTORY_RESET_BUTTON);

    /* Register callback for handling ZCL commands. */
    auto dev_cb = zbm::tpl_device_cb<
	zbm::dev_cb_handlers_desc_t{ .error_handler = on_dev_cb_error }
	//main instance
	//,zbm::on_set_attribute_value<&on_set_base_config<ld2412_1>>(^^device_ctx_t::ep1, kAttrBaseCfg)
	//,zbm::on_set_attribute_value<&on_set_light_sense<ld2412_1>>(^^device_ctx_t::ep1, kAttrLightSense)
	//,zbm::on_set_attribute_value<ld2412_1, &ld2412::Instance::set_still_thresholds_raw>(^^device_ctx_t::ep1, kAttrStillThr)
	//,zbm::on_set_attribute_value<ld2412_1, &ld2412::Instance::set_move_thresholds_raw >(^^device_ctx_t::ep1, kAttrMoveThr)
	//,zbm::on_set_attribute_value<ld2412_1, &ld2412::Instance::collect_statistics      >(^^device_ctx_t::ep1, kAttrStatWinSize)
	//,zbm::on_set_attribute_value<ld2412_1, &ld2412::Instance::switch_bluetooth        >(^^device_ctx_t::ep1, kAttrBT)
	//aux instance
	//,zbm::on_set_attribute_value<&on_set_base_config<ld2412_2>>(^^device_ctx_t::ep2, kAttrBaseCfg)
	//,zbm::on_set_attribute_value<&on_set_light_sense<ld2412_2>>(^^device_ctx_t::ep2, kAttrLightSense)
	//,zbm::on_set_attribute_value<ld2412_2, &ld2412::Instance::set_still_thresholds_raw>(^^device_ctx_t::ep2, kAttrStillThr)
	//,zbm::on_set_attribute_value<ld2412_2, &ld2412::Instance::set_move_thresholds_raw >(^^device_ctx_t::ep2, kAttrMoveThr)
	//,zbm::on_set_attribute_value<ld2412_2, &ld2412::Instance::collect_statistics      >(^^device_ctx_t::ep2, kAttrStatWinSize)
	//,zbm::on_set_attribute_value<ld2412_2, &ld2412::Instance::switch_bluetooth        >(^^device_ctx_t::ep2, kAttrBT)
    >;

    ZB_ZCL_REGISTER_DEVICE_CB(dev_cb);

    /* Register device context (endpoints). */
    ZB_AF_REGISTER_DEVICE_CTX(zb_ctx.device_context());

    err = settings_load();

    zb_set_ed_timeout(ED_AGING_TIMEOUT_64MIN);
    zb_set_keepalive_timeout(ZB_MILLISECONDS_TO_BEACON_INTERVAL(kKeepAliveTimeout));

    zigbee_configure_sleepy_behavior(true);
    power_down_unused_ram();

    zigbee_enable();

    while (1) {
	k_sleep(K_FOREVER);
    }

    return 0;
}
