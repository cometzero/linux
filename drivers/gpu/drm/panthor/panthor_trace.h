/* SPDX-License-Identifier: GPL-2.0 OR MIT */
/* Copyright 2025 ARM Limited. All rights reserved. */

#ifndef __PANTHOR_TRACE_H__
#define __PANTHOR_TRACE_H__

#include <linux/args.h>

#include "panthor_trace_defs.h"

#define DEREF_PTR1(src, first, rest...) src->first
#define DEREF_PTR2(src, first, rest...) src->first, DEREF_PTR1(src, rest)
#define DEREF_PTR3(src, first, rest...) src->first, DEREF_PTR2(src, rest)
#define DEREF_PTR4(src, first, rest...) src->first, DEREF_PTR3(src, rest)
#define DEREF_PTR5(src, first, rest...) src->first, DEREF_PTR4(src, rest)
#define DEREF_PTR6(src, first, rest...) src->first, DEREF_PTR5(src, rest)
#define DEREF_PTR7(src, first, rest...) src->first, DEREF_PTR6(src, rest)
#define DEREF_PTR8(src, first, rest...) src->first, DEREF_PTR7(src, rest)
#define DEREF_PTR9(src, first, rest...) src->first, DEREF_PTR8(src, rest)
#define DEREF_PTRS(src, ptrs...) CONCATENATE(DEREF_PTR, COUNT_ARGS(ptrs))(src, ptrs)

#define MAKE_STRUCT_FIELDS1(a, b...) a;
#define MAKE_STRUCT_FIELDS2(a, b...) a; MAKE_STRUCT_FIELDS1(b)
#define MAKE_STRUCT_FIELDS3(a, b...) a; MAKE_STRUCT_FIELDS2(b)
#define MAKE_STRUCT_FIELDS4(a, b...) a; MAKE_STRUCT_FIELDS3(b)
#define MAKE_STRUCT_FIELDS5(a, b...) a; MAKE_STRUCT_FIELDS4(b)
#define MAKE_STRUCT_FIELDS6(a, b...) a; MAKE_STRUCT_FIELDS5(b)
#define MAKE_STRUCT_FIELDS7(a, b...) a; MAKE_STRUCT_FIELDS6(b)
#define MAKE_STRUCT_FIELDS8(a, b...) a; MAKE_STRUCT_FIELDS7(b)
#define MAKE_STRUCT_FIELDS9(a, b...) a; MAKE_STRUCT_FIELDS8(b)
#define MAKE_STRUCT_FIELDS(args...) CONCATENATE(MAKE_STRUCT_FIELDS, COUNT_ARGS(args))(args)

#define DEFINE_PANTHOR_EVENT_FAMILY(__family_name, __proto, __args, \
				    __struct_entry, __fast_assign, __printk) \
	struct __family_name##_guard { \
		MAKE_STRUCT_FIELDS(__proto) \
	}; \
	static inline struct __family_name##_guard __##__family_name##_begin(__proto) \
	{ \
		trace_##__family_name##_work_begin(__args); \
		return (struct __family_name##_guard){ __args }; \
	} \
	static inline void __##__family_name##_end(struct __family_name##_guard *t) \
	{ \
		trace_##__family_name##_work_end(DEREF_PTRS(t, __args)); \
	} \
	DEFINE_CLASS(__family_name##_guard, struct __family_name##_guard, \
		     __##__family_name##_end(&_T), \
		     __##__family_name##_begin(__args), \
		     __proto \
	)

#undef TRACE_EVENT
#define TRACE_EVENT(...)
#undef TRACE_EVENT_FN
#define TRACE_EVENT_FN(...)
#undef DECLARE_EVENT_CLASS
#define DECLARE_EVENT_CLASS(...)
#undef DEFINE_EVENT
#define DEFINE_EVENT(...)
#undef DEFINE_EVENT_FN
#define DEFINE_EVENT_FN(...)

#define TRACE_HEADER_MULTI_READ
#include "panthor_trace_defs.h"
#undef TRACE_HEADER_MULTI_READ

#undef DEFINE_EVENT_FN
#undef DECLARE_EVENT_CLASS
#undef DEFINE_EVENT
#undef TRACE_EVENT_FN
#undef TRACE_EVENT

#endif /* __PANTHOR_TRACE_H__ */
