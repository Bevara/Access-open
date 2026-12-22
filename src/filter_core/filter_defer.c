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

static const GF_FilterRegister *gf_fs_find_registered(GF_FilterSession *fsess, const char *name)
{
	u32 i, count = gf_list_count(fsess->registry);
	for (i=0; i<count; i++) {
		const GF_FilterRegister *freg = gf_list_get(fsess->registry, i);
		if (!strcmp(freg->name, name)) return freg;
	}
	return NULL;
}

/*whether a filter converts what the pid is to what is asked of it. gf_filter_pid_caps_negociate_match() looks at the names of the
properties only, and lets the filter refuse the values once loaded: too late to know if another one is needed*/
static Bool freg_converts(const GF_FilterRegister *freg, GF_FilterPid *pid)
{
	u32 i, pass;
	if (!freg_in_chains(freg) || !freg->reconfigure_output || (freg==pid->filter->freg)) return GF_FALSE;
	if (gf_list_find(pid->filter->blacklisted, (void *)freg)>=0) return GF_FALSE;
	if (pid->adapters_blacklist && (gf_list_find(pid->adapters_blacklist, (void *)freg)>=0)) return GF_FALSE;
	if (!gf_filter_pid_caps_match(pid, freg, NULL, NULL, NULL, pid->filter->dst_filter, -1)) return GF_FALSE;
	if (!gf_filter_pid_caps_negociate_match(pid, freg)) return GF_FALSE;

	//first what it takes, then what it gives; a filter that lists no value for a property is given the benefit of the doubt
	for (pass=0; pass<2; pass++) {
		u32 idx=0;
		while (1) {
			u32 p4cc=0;
			const char *pname=NULL;
			Bool listed=GF_FALSE, found=GF_FALSE;
			const GF_PropertyValue *p = gf_props_enum_property(pid->caps_negotiate, &idx, &p4cc, &pname);
			if (!p) break;
			if (!pass) p = p4cc ? gf_filter_pid_get_property(pid, p4cc) : gf_filter_pid_get_property_str(pid, pname);
			if (!p) continue;
			for (i=0; i<freg->nb_caps; i++) {
				const GF_FilterCapability *cap = &freg->caps[i];
				if (!(cap->flags & GF_CAPFLAG_RECONFIG) || !(cap->flags & (pass ? GF_CAPFLAG_OUTPUT : GF_CAPFLAG_INPUT))) continue;
				if (p4cc ? (cap->code!=p4cc) : (!cap->name || !pname || strcmp(cap->name, pname))) continue;
				//no value: decided by the filter
				if (!cap->val.value.uint) return GF_TRUE;
				listed = GF_TRUE;
				if (gf_props_equal(p, &cap->val)) found = GF_TRUE;
			}
			if (listed && !found) return GF_FALSE;
		}
	}
	return GF_TRUE;
}

Bool gf_filter_pid_defer_adapter(GF_FilterPid *pid)
{
	u32 i, count;
	Bool do_wait;
	GF_List *dests;
	GF_Filter *dst = NULL;
	GF_FilterSession *fsess = pid->filter->session;

	if (!fsess->on_unresolved) return GF_FALSE;
	if (pid->defer_adapter) {
		if (pid->defer_waiting && !fsess->in_final_flush) return GF_TRUE;
		//answered, or nobody will: let the packets through again
		for (i=0; i<pid->num_destinations; i++) {
			GF_FilterPidInst *pidi = gf_list_get(pid->destinations, i);
			if (!pidi->defer_blocked) continue;
			pidi->defer_blocked = GF_FALSE;
			safe_int_dec(&pidi->detach_pending);
		}
		pid->defer_adapter = pid->defer_waiting = GF_FALSE;
	}
	if (fsess->in_final_flush || pid->defer_adapter_exhausted) return GF_FALSE;

	count = gf_list_count(fsess->registry);
	for (i=0; i<count; i++) {
		if (freg_converts(gf_list_get(fsess->registry, i), pid)) return GF_FALSE;
	}
	for (i=0; i<pid->num_destinations && !dst; i++) {
		GF_FilterPidInst *pidi = gf_list_get(pid->destinations, i);
		if (gf_list_find(pid->caps_negotiate_pidi_list, pidi)>=0) dst = pidi->filter;
	}
	if (!dst) dst = pid->caps_dst_filter;
	if (!dst) return GF_FALSE;

	if (!pid->defer_id) pid->defer_id = ++fsess->last_defer_pid;
	pid->defer_request = ++fsess->last_defer_request;
	pid->defer_adapter = GF_TRUE;
	dests = gf_list_new();
	gf_list_add(dests, dst);
	fsess->unresolved_dests = dests;
	do_wait = fsess->on_unresolved(fsess->on_unresolved_udta, pid, pid->defer_id, pid->defer_request);
	fsess->unresolved_dests = NULL;
	gf_list_del(dests);
	if (!do_wait) {
		pid->defer_adapter = GF_FALSE;
		pid->defer_adapter_exhausted = GF_TRUE;
		return GF_FALSE;
	}
	GF_LOG(GF_LOG_INFO, GF_LOG_FILTER, ("PID %s in filter %s suspended until a conversion filter to %s is found\n", pid->name, pid->filter->name, dst->name));
	pid->defer_waiting = GF_TRUE;
	//the destination does not know the format of what it was already sent
	for (i=0; i<pid->num_destinations; i++) {
		GF_FilterPidInst *pidi = gf_list_get(pid->destinations, i);
		if (gf_list_find(pid->caps_negotiate_pidi_list, pidi)<0) continue;
		pidi->defer_blocked = GF_TRUE;
		safe_int_inc(&pidi->detach_pending);
		if (!pidi->filter->sticky) pidi->filter->sticky = 2;
	}
	return GF_TRUE;
}

void gf_filter_defer_adapter_task(GF_FSTask *task)
{
	u32 i;
	GF_Filter *filter = task->filter;
	if (filter->finalized || filter->removed) return;
	if (!filter->session->in_final_flush) {
		for (i=0; i<filter->num_output_pids; i++) {
			GF_FilterPid *pid = gf_list_get(filter->output_pids, i);
			if (!pid || !pid->defer_adapter || !pid->defer_waiting) continue;
			task->requeue_request = GF_TRUE;
			task->schedule_next_time = gf_sys_clock_high_res() + 5000;
			return;
		}
	}
	gf_filter_renegotiate_output_task(task);
}

GF_EXPORT
GF_Err gf_fs_defer_done(GF_FilterSession *fsess, u32 request, const char *filter_name)
{
	const GF_FilterRegister *freg = NULL;
	GF_FilterPid *pid;
	if (!fsess || !request) return GF_BAD_PARAM;
	pid = gf_fs_get_deferred(fsess, request, NULL);
	if (!pid) return GF_NOT_FOUND;

	//a conversion filter: gf_filter_renegotiate_output() finds it among those registered
	if (pid->defer_adapter) {
		if (!filter_name) pid->defer_adapter_exhausted = GF_TRUE;
		else if (strcmp(filter_name, "*")) {
			freg = gf_fs_find_registered(fsess, filter_name);
			if (!freg) return GF_FILTER_NOT_FOUND;
			if (!freg_converts(freg, pid)) return GF_NOT_SUPPORTED;
		}
		pid->defer_waiting = GF_FALSE;
		return GF_OK;
	}
	//filters came for another pid: search again, and ask again if they do not help
	if (filter_name && !strcmp(filter_name, "*")) {
		pid->defer_step = NULL;
		pid->defer_waiting = GF_FALSE;
		return GF_OK;
	}
	if (filter_name) {
		freg = gf_fs_find_registered(fsess, filter_name);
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
	if (pid->defer_adapter) {
		nb_out = count;
		count = pid->adapters_blacklist ? gf_list_count(pid->adapters_blacklist) : 0;
		for (i=0; i<count; i++) {
			const GF_FilterRegister *freg = gf_list_get(pid->adapters_blacklist, i);
			if (nb_out) js_add(&t, ",");
			nb_out++;
			js_str(&t, freg->name);
		}
		//what the destination asks for
		js_add(&t, "],\"convert\":[");
		idx = nb_out = 0;
		while (1) {
			u32 p4cc=0;
			const char *pname=NULL;
			const GF_PropertyValue *p = gf_props_enum_property(pid->caps_negotiate, &idx, &p4cc, &pname);
			if (!p) break;
			if (nb_out) js_add(&t, ",");
			nb_out++;
			js_add(&t, "[");
			if (p4cc) js_num(&t, p4cc);
			else js_str(&t, pname);
			js_add(&t, ",");
			js_val(&t, p);
			js_add(&t, "]");
		}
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
