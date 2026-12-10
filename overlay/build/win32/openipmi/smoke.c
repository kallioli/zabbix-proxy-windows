/*
 * Link check for the MSVC build of OpenIPMI: references the entry points the
 * proxy's IPMI checks call, so that a library missing any of them fails here
 * rather than at the end of the proxy build. It is linked, never run.
 *
 *   cl /MT /DOPENIPMI_STATIC /I<install>\include smoke.c
 *      <install>\lib\OpenIPMI.lib <vcpkg>\lib\libcrypto.lib
 *      ws2_32.lib bcrypt.lib crypt32.lib advapi32.lib user32.lib
 */
#include <OpenIPMI/ipmiif.h>
#include <OpenIPMI/ipmi_lan.h>
#include <OpenIPMI/ipmi_auth.h>
#include <OpenIPMI/os_handler.h>

static void	*refs[] =
{
	(void *)ipmi_init,
	(void *)ipmi_ip_setup_con,
	(void *)ipmi_lanp_setup_con,
	(void *)ipmi_open_domain,
	(void *)ipmi_domain_close,
	(void *)ipmi_domain_pointer_cb,
	(void *)ipmi_domain_add_entity_update_handler,
	(void *)ipmi_entity_add_sensor_update_handler,
	(void *)ipmi_entity_add_control_update_handler,
	(void *)ipmi_sensor_id_get_reading,
	(void *)ipmi_sensor_id_get_states,
	(void *)ipmi_sensor_id_get_thresholds,
	(void *)ipmi_control_id_get_val,
	(void *)ipmi_control_id_set_val,
	(void *)ipmi_get_threshold_string
};

int	main(void)
{
	return NULL == refs[0];
}
