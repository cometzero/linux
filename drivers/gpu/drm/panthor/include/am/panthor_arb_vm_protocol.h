/* SPDX-License-Identifier: GPL-2.0 or MIT */
/* Copyright 2024 ARM Limited. All rights reserved. */

/*
 * This is the Arbiter - VM protocol header.
 * It is a single source of implementation of the Arbiter - VM protocol and it
 * should be used by the modules implementing the communication channel between
 * the arbiter and the VM.
 */

#ifndef _PANTHOR_ARB_VM_PROTOCOL_H_
#define _PANTHOR_ARB_VM_PROTOCOL_H_

#include <linux/errno.h>
#include <linux/types.h>

/*
 * Protocol versioning
 */
#define ARB_VM_PROTOCOL_V1 0x1
#define ARB_VM_PROTOCOL_V2 0x2
#define ARB_VM_PROTOCOL_V3 0x3

#define MIN_SUPPORTED_VERSION 0x1

#define CURRENT_VERSION ARB_VM_PROTOCOL_V3

/*
 * Arbiter to VM message IDs
 */
#define ARB_VM_GPU_STOP 0x01
#define ARB_VM_INIT 0x04

/*
 * VM to Arbiter message IDs
 */
#define VM_ARB_INIT 0x05
#define VM_ARB_GPU_REQUEST 0x08
#define VM_ARB_GPU_STOPPED 0x09

/*
 * Messages fields masks
 */
#define MESSAGE_ID_MASK 0xFF
#define ACK_MASK 0x1
#define VERSION_MASK 0x7F
#define REQUEST_MASK 0x1
#define PRIORITY_MASK 0x3

/*
 * Message field offsets
 */
#define FREQUENCY_OFFSET 8
#define VERSION_OFFSET 9
#define PRIORITY_OFFSET 8
#define ACK_OFFSET 8
#define REQUEST_OFFSET 16

/**
 * arb_vm_gpu_stop_build_msg() - Builds the ARB_VM_GPU_STOP message.
 * @payload:	Pointer to return the built message payload.
 *
 * Builds the ARB_VM_GPU_STOP message according to the definitions of the
 * VM-Arbiter protocol.
 *
 * Return: 0 if successful, otherwise a negative error code.
 */
static inline int arb_vm_gpu_stop_build_msg(u64 *payload)
{
	u8 msg_id = ARB_VM_GPU_STOP;

	if (!payload)
		return -EINVAL;

	*payload = msg_id;

	return 0;
}

/**
 * arb_vm_init_build_msg() - Builds the ARB_VM_INIT message.
 * @payload:		Pointer to return the built message payload.
 * @ack:		True if this in response to receiving a VM_ARB_INIT
 *				message.
 * @version:		Protocol version to use.
 *
 * Builds the ARB_VM_INIT message according to the definitions of the
 * VM-Arbiter protocol.
 *
 * Return: 0 if successful, otherwise a negative error code.
 */
static inline int arb_vm_init_build_msg(u8 ack, u8 version, u64 *payload)
{
	u8 msg_id = ARB_VM_INIT;

	if (!payload)
		return -EINVAL;

	*payload = msg_id;
	*payload |= ((u64)ack & ACK_MASK) << ACK_OFFSET;
	*payload |= ((u64)version & VERSION_MASK) << VERSION_OFFSET;

	return 0;
}

#define MAX_SHADER_COUNT_MASK 0xFF
#define MAX_NX_COUNT_MASK 0xFF

#define MAX_SHADER_COUNT_OFFSET 32
#define MAX_NX_COUNT_OFFSET 48

/**
 * set_msg_max_counts() - Set max-count fields in an ARB_VM_INIT payload.
 * @max_shader_count: Maximum shader core count to advertise.
 * @max_nx_count: Maximum NX core count to advertise.
 * @payload: Pointer to the ARB_VM_INIT payload to update.
 *
 * Update an already initialized ARB_VM_INIT payload with the protocol v3
 * MAX_SHADER_COUNT and MAX_NX_COUNT fields.
 *
 * Return: 0 if successful, otherwise a negative error code.
 */
static inline int set_msg_max_counts(u8 max_shader_count, u8 max_nx_count,
				     u64 *payload)
{
	if (!payload)
		return -EINVAL;

	*payload |= ((u64)max_shader_count & MAX_SHADER_COUNT_MASK) <<
		    MAX_SHADER_COUNT_OFFSET;
	*payload |= ((u64)max_nx_count & MAX_NX_COUNT_MASK) <<
		    MAX_NX_COUNT_OFFSET;

	return 0;
}

/**
 * vm_arb_init_build_msg() - Builds the VM_ARB_INIT message.
 * @payload:	Pointer to return the built message payload.
 * @ack:	True if this in response to receiving a ARB_VM_INIT
 *			message.
 * @version:	Protocol version to use.
 * @request:	True if requesting GPU access as a part of the handshake
 *
 * Builds the VM_ARB_INIT message according to the definitions of the
 * VM-Arbiter protocol.
 *
 * Return: 0 if successful, otherwise a negative error code.
 */
static inline int vm_arb_init_build_msg(u8 ack, u8 version, u8 request,
					u64 *payload)
{
	u8 msg_id = VM_ARB_INIT;
	u64 enc_msg;

	if (!payload)
		return -EINVAL;

	enc_msg = msg_id;
	enc_msg |= ((u64)ack & ACK_MASK) << ACK_OFFSET;
	enc_msg |= ((u64)version & VERSION_MASK) << VERSION_OFFSET;
	enc_msg |= ((u64)request & REQUEST_MASK) << REQUEST_OFFSET;

	*payload = enc_msg;

	return 0;
}

/**
 * vm_arb_gpu_request_build_msg() - Builds the VM_ARB_GPU_REQUEST message.
 * @priority:	The priority value that is part of the GPU_REQUEST message.
 * @payload:	Pointer to return the built message payload.
 *
 * Builds the VM_ARB_GPU_REQUEST message according to the definitions of the
 * VM-Arbiter protocol.
 *
 * Return: 0 if successful, otherwise a negative error code.
 */
static inline int vm_arb_gpu_request_build_msg(u8 priority, u64 *payload)
{
	u8 msg_id = VM_ARB_GPU_REQUEST;
	u64 enc_msg;

	if (!payload)
		return -EINVAL;

	enc_msg = msg_id;
	enc_msg |= ((u64)priority & PRIORITY_MASK) << PRIORITY_OFFSET;

	*payload = enc_msg;

	return 0;
}

/**
 * vm_arb_gpu_stopped_build_msg() - Builds the VM_ARB_GPU_STOPPED message.
 * @priority:	The priority value that is part of the GPU_STOPPED message.
 * @payload:	Pointer to return the built message payload.
 *
 * Builds the VM_ARB_GPU_STOPPED message according to the definitions of the
 * VM-Arbiter protocol.
 *
 * Return: 0 if successful, otherwise a negative error code.
 */
static inline int vm_arb_gpu_stopped_build_msg(u8 priority, u64 *payload)
{
	u8 msg_id = VM_ARB_GPU_STOPPED;
	u64 enc_msg;

	if (!payload)
		return -EINVAL;

	enc_msg = msg_id;
	enc_msg |= ((u64)priority & PRIORITY_MASK) << PRIORITY_OFFSET;

	*payload = enc_msg;

	return 0;
}

/**
 * get_msg_id() - Gets the message ID from the payload.
 * @payload:	Message payload.
 * @msg_id:	The pointer to return the message ID from the payload.
 *
 * Gets the message ID from the payload according to the definitions of the
 * VM-Arbiter protocol.
 *
 * Return: 0 if successful, otherwise a negative error code.
 */
static inline int get_msg_id(u64 *payload, u8 *msg_id)
{
	if (!payload || !msg_id)
		return -EINVAL;

	*msg_id = (u8)(*payload & MESSAGE_ID_MASK);

	return 0;
}

/**
 * get_msg_max_counts() - Gets the protocol v3 NX and shader count fields.
 * @payload:		Message payload.
 * @max_shader_count:	Pointer to return the maximum shader count.
 * @max_nx_count:	Pointer to return the maximum NX count.
 *
 * Gets the max core mask from the payload according to the definitions of
 * the VM-Arbiter protocol v3.
 *
 * Return: 0 if successful, otherwise a negative error code.
 */
static inline int get_msg_max_counts(u64 *payload, u8 *max_shader_count,
				     u8 *max_nx_count)
{
	if (!payload || !max_shader_count || !max_nx_count)
		return -EINVAL;

	*max_shader_count = (u8)((*payload >> MAX_SHADER_COUNT_OFFSET) &
				  MAX_SHADER_COUNT_MASK);
	*max_nx_count = (u8)((*payload >> MAX_NX_COUNT_OFFSET) &
			      MAX_NX_COUNT_MASK);

	return 0;
}

/**
 * get_msg_protocol_version() - Gets the protocol version field from the
 *                              payload.
 * @payload: Message payload.
 * @version: Pointer to return the message's protocol version.
 *
 * Gets the protocol version field from the payload according to the definitions
 * of the VM-Arbiter protocol. The result is undefined if the message is not a
 * ARB_VM_INIT or VM_ARB_INIT.
 *
 * Return: 0 if successful, otherwise a negative error code.
 */
static inline int get_msg_protocol_version(u64 *payload, u8 *version)
{
	if (!payload || !version)
		return -EINVAL;

	*version = (u8)((*payload >> VERSION_OFFSET) & VERSION_MASK);
	return 0;
}

/**
 * get_msg_init_ack() - Gets the ACK field from the payload.
 * @payload: Message payload.
 * @ack:     Pointer to return the message's ACK state.
 *
 * Gets the ACK field from the payload according to the definitions of the
 * VM-Arbiter protocol. The result is undefined if the message is not a
 * ARB_VM_INIT or VM_ARB_INIT.
 *
 * Return: 0 if successful, otherwise a negative error code.
 */
static inline int get_msg_init_ack(u64 *payload, u8 *ack)
{
	if (!payload || !ack)
		return -EINVAL;

	*ack = (u8)((*payload >> ACK_OFFSET) & ACK_MASK);
	return 0;
}

#endif /* _PANTHOR_ARB_VM_PROTOCOL_ */
