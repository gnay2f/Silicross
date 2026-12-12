/* SPDX-License-Identifier: GPL-2.0-or-later */
/* The Phoenix2 render node the isolated Metal-open test sees. */
#include <string.h>
#include <stela/host.h>

#include "nir_builder.h"

unsigned int stela_libc_drm_devices(void);
void stela_libc_drm_device(unsigned int index, struct stela_libc_drm_device *device);

unsigned int stela_libc_drm_devices(void)
{
	return 1;
}

void stela_libc_drm_device(unsigned int index, struct stela_libc_drm_device *device)
{
	memset(device, 0, sizeof(*device));
	if (index != 0)
		return;
	device->vendor = 0x1002;
	device->device = 0x15c8;
	device->revision = 0xc9;
	device->bus = 4;
}

/* A stage for the hosted point, line and triangle pipeline checks. */
nir_shader *stela_radv_host_vertex(const nir_shader_compiler_options *options);

nir_shader *stela_radv_host_vertex(const nir_shader_compiler_options *options)
{
	nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_VERTEX, options, "fixture_vertex");
	nir_variable *position =
		nir_variable_create(b.shader, nir_var_shader_out, glsl_vec4_type(), "position");
	position->data.location = VARYING_SLOT_POS;
	nir_store_var(&b, position, nir_imm_vec4(&b, 0.0f, 0.0f, 0.0f, 1.0f), 0xf);
	return b.shader;
}
