/*
 *			GPAC - Multimedia Framework C SDK
 *
 *			Copyright (c) Bevara 2026
 *					All rights reserved
 *
 *  This file is part of GPAC / filters sub-project
 *
 *  GPAC is free software; you can redistribute it and/or modify
 *  it under the terms of the GNU Lesser General Public License as published by
 *  the Free Software Foundation; either version 2, or (at your option)
 *  any later version.
 *
 *  GPAC is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *  GNU Lesser General Public License for more details.
 *
 *  You should have received a copy of the GNU Lesser General Public
 *  License along with this library; see the file COPYING.  If not, write to
 *  the Free Software Foundation, 675 Mass Ave, Cambridge, MA 02139, USA.
 *
 */

/*
 * Deferred resolution of the filter graph: a PID no registered filter can take is suspended, not ended, until the application
 * has registered the missing filters. The suspension itself is in gf_filter_pid_init_task(). This file holds the API, and the
 * description of the PID an application needs to look for a filter in a catalog.
 */

#include "filter_session.h"

GF_EXPORT
void gf_fs_set_unresolved_callback(GF_FilterSession *fsess, gf_fs_on_unresolved_pid on_unresolved, void *udta)
{
	if (!fsess) return;
	fsess->on_unresolved = on_unresolved;
	fsess->on_unresolved_udta = udta;
}

Bool gf_filter_has_deferred_pids(GF_Filter *filter)
{
	u32 i;
	for (i=0; i<filter->num_output_pids; i++) {
		GF_FilterPid *pid = gf_list_get(filter->output_pids, i);
		if (pid && pid->defer_waiting) return GF_TRUE;
	}
	return GF_FALSE;
}

/*a pid may be gone by the time its filter is found: never keep its address, look for its request*/
static GF_FilterPid *gf_fs_get_deferred(GF_FilterSession *fsess, u32 request, u32 *nb_deferred)
{
	GF_FilterPid *res = NULL;
	u32 i, j, count;
	gf_mx_p(fsess->filters_mx);
	count = gf_list_count(fsess->filters);
	for (i=0; i<count; i++) {
		GF_Filter *filter = gf_list_get(fsess->filters, i);
		if (!filter || filter->finalized || filter->removed) continue;
		for (j=0; j<filter->num_output_pids; j++) {
			GF_FilterPid *pid = gf_list_get(filter->output_pids, j);
			if (!pid || !pid->defer_waiting || pid->destroyed || pid->removed) continue;
			if (nb_deferred) (*nb_deferred)++;
			if (pid->defer_request==request) res = pid;
		}
	}
	gf_mx_v(fsess->filters_mx);
	return res;
}

GF_EXPORT
u32 gf_fs_get_deferred_count(GF_FilterSession *fsess)
{
	u32 nb = 0;
	if (fsess && fsess->on_unresolved) gf_fs_get_deferred(fsess, 0, &nb);
	return nb;
}

/*same rules as for the link resolution*/
static Bool freg_in_chains(const GF_FilterRegister *freg)
{
	return (freg->configure_pid && !(freg->flags & (GF_FS_REG_EXPLICIT_ONLY|GF_FS_REG_SCRIPT|GF_FS_REG_CUSTOM))) ? GF_TRUE : GF_FALSE;
}

GF_EXPORT
GF_Err gf_fs_defer_done(GF_FilterSession *fsess, u32 request, const char *filter_name)
{
	const GF_FilterRegister *freg = NULL;
	GF_FilterPid *pid;
	if (!fsess || !request) return GF_BAD_PARAM;
	pid = gf_fs_get_deferred(fsess, request, NULL);
	if (!pid) return GF_NOT_FOUND;

	//filters came for another pid: search again, and ask again if they do not help
	if (filter_name && !strcmp(filter_name, "*")) {
		pid->defer_step = NULL;
		pid->defer_waiting = GF_FALSE;
		return GF_OK;
	}
	if (filter_name) {
		u32 i, count = gf_list_count(fsess->registry);
		for (i=0; i<count; i++) {
			freg = gf_list_get(fsess->registry, i);
			if (!strcmp(freg->name, filter_name)) break;
			freg = NULL;
		}
		if (!freg) return GF_FILTER_NOT_FOUND;
		if (!freg_in_chains(freg)
			|| (freg==pid->filter->freg)
			|| (gf_list_find(pid->filter->blacklisted, (void *)freg)>=0)
			|| !gf_filter_pid_caps_match(pid, freg, NULL, NULL, NULL, pid->filter->dst_filter, -1)
		)
			return GF_NOT_SUPPORTED;
	}
	pid->defer_step = freg;
	pid->defer_exhausted = freg ? GF_FALSE : GF_TRUE;
	//the init task of the pid is still queued, and proceeds when it finds this unset
	pid->defer_waiting = GF_FALSE;
	return GF_OK;
}

typedef struct
{
	char *data;
	u32 size, alloc;
	Bool oom;
} JSONText;

static void js_add(JSONText *t, const char *str)
{
	u32 len = (u32) strlen(str);
	if (t->oom) return;
	if (t->size + len + 1 > t->alloc) {
		u32 alloc = 2 * (t->size + len + 1);
		char *data = gf_realloc(t->data, alloc);
		if (!data) {
			t->oom = GF_TRUE;
			return;
		}
		t->data = data;
		t->alloc = alloc;
	}
	memcpy(t->data + t->size, str, len+1);
	t->size += len;
}

static void js_num(JSONText *t, s64 val)
{
	char szNum[30];
	sprintf(szNum, LLD, val);
	js_add(t, szNum);
}

static void js_str(JSONText *t, const char *str)
{
	char szC[10];
	js_add(t, "\"");
	while (str && *str) {
		u8 c = (u8) *str;
		if ((c<0x20) || (c=='"') || (c=='\\')) sprintf(szC, "\\u%04x", c);
		else {
			szC[0] = c;
			szC[1] = 0;
		}
		js_add(t, szC);
		str++;
	}
	js_add(t, "\"");
}

/*null for types a capability is not compared by*/
static void js_val(JSONText *t, const GF_PropertyValue *p)
{
	switch (p->type) {
	case GF_PROP_STRING:
	case GF_PROP_STRING_NO_COPY:
	case GF_PROP_NAME:
		js_str(t, p->value.string);
		break;
	case GF_PROP_BOOL:
		js_add(t, p->value.boolean ? "true" : "false");
		break;
	case GF_PROP_SINT:
		js_num(t, p->value.sint);
		break;
	default:
		if ((p->type==GF_PROP_UINT) || (p->type==GF_PROP_4CC) || (p->type>=GF_PROP_FIRST_ENUM))
			js_num(t, p->value.uint);
		else
			js_add(t, "null");
	}
}

/*[ [property, value, flags, priority], ... ], null between two bundles*/
static void js_caps(JSONText *t, const GF_FilterCapability *caps, u32 nb_caps)
{
	u32 i;
	js_add(t, "[");
	for (i=0; i<nb_caps; i++) {
		if (caps[i].flags & GF_CAPFLAG_RECONFIG) break;
		if (i) js_add(t, ",");
		if (!(caps[i].flags & GF_CAPFLAG_IN_BUNDLE)) {
			js_add(t, "null");
			continue;
		}
		js_add(t, "[");
		if (caps[i].code) js_num(t, caps[i].code);
		else js_str(t, caps[i].name);
		js_add(t, ",");
		js_val(t, &caps[i].val);
		js_add(t, ",");
		js_num(t, caps[i].flags);
		js_add(t, ",");
		js_num(t, caps[i].priority);
		js_add(t, "]");
	}
	js_add(t, "]");
}

GF_EXPORT
char *gf_fs_describe_unresolved(GF_FilterSession *fsess, GF_FilterPid *pid)
{
	JSONText t;
	u32 i, idx, count, nb_out;
	if (!fsess || !pid) return NULL;
	memset(&t, 0, sizeof(JSONText));

	js_add(&t, "{\"request\":");
	js_num(&t, pid->defer_request);
	js_add(&t, ",\"pid\":");
	js_num(&t, pid->defer_id);
	js_add(&t, ",\"name\":");
	js_str(&t, pid->name);
	js_add(&t, ",\"from\":");
	js_str(&t, pid->filter->freg->name);
	js_add(&t, ",\"extTrusted\":");
	js_add(&t, pid->ext_not_trusted ? "false" : "true");

	js_add(&t, ",\"props\":[");
	idx = nb_out = 0;
	while (1) {
		u32 p4cc=0;
		const char *pname=NULL;
		const GF_PropertyValue *p = gf_filter_pid_enum_properties(pid, &idx, &p4cc, &pname);
		if (!p) break;
		if (!p4cc && !pname) continue;
		if (nb_out) js_add(&t, ",");
		nb_out++;
		js_add(&t, "[");
		if (p4cc) js_num(&t, p4cc);
		else js_str(&t, pname);
		js_add(&t, ",");
		//long strings are data, not something to select a filter by
		if ((p->type==GF_PROP_STRING) && p->value.string && (strlen(p->value.string)>1000)) js_add(&t, "null");
		else js_val(&t, p);
		js_add(&t, "]");
	}

	js_add(&t, "],\"refused\":[");
	count = gf_list_count(pid->filter->blacklisted);
	for (i=0; i<count; i++) {
		const GF_FilterRegister *freg = gf_list_get(pid->filter->blacklisted, i);
		if (i) js_add(&t, ",");
		js_str(&t, freg->name);
	}

	js_add(&t, "],\"dests\":[");
	count = gf_list_count(fsess->unresolved_dests);
	for (i=0; i<count; i++) {
		GF_Filter *dst = gf_list_get(fsess->unresolved_dests, i);
		if (i) js_add(&t, ",");
		js_add(&t, "{\"name\":");
		js_str(&t, dst->freg->name);
		js_add(&t, ",\"encoder\":");
		js_num(&t, dst->encoder_codec_id);
		js_add(&t, ",\"caps\":");
		if (dst->forced_caps) js_caps(&t, dst->forced_caps, dst->nb_forced_caps);
		else js_caps(&t, dst->freg->caps, dst->freg->nb_caps);
		js_add(&t, "}");
	}

	js_add(&t, "],\"filters\":[");
	count = gf_list_count(fsess->registry);
	for (i=0; i<count; i++) {
		const GF_FilterRegister *freg = gf_list_get(fsess->registry, i);
		if (i) js_add(&t, ",");
		js_add(&t, "{\"name\":");
		js_str(&t, freg->name);
		js_add(&t, ",\"priority\":");
		js_num(&t, freg->priority);
		//a filter without caps here is registered, and never part of a chain
		if (freg_in_chains(freg)) {
			js_add(&t, ",\"caps\":");
			js_caps(&t, freg->caps, freg->nb_caps);
		}
		js_add(&t, "}");
	}
	js_add(&t, "]}");

	if (t.oom) {
		gf_free(t.data);
		return NULL;
	}
	return t.data;
}

static const struct
{
	const char *name;
	u32 value;
} CapNames[] = {
#define DEF_NAME(_name)	{ #_name, _name },
#include "filter_names.h"
#undef DEF_NAME
};

GF_EXPORT
char *gf_fs_get_cap_names()
{
	JSONText t;
	u32 i;
	memset(&t, 0, sizeof(JSONText));
	js_add(&t, "{");
	for (i=0; i<GF_ARRAY_LENGTH(CapNames); i++) {
		if (i) js_add(&t, ",");
		js_str(&t, CapNames[i].name);
		js_add(&t, ":");
		js_num(&t, CapNames[i].value);
	}
	js_add(&t, "}");
	if (t.oom) {
		gf_free(t.data);
		return NULL;
	}
	return t.data;
}
