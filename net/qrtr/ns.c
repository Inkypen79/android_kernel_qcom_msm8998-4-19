// SPDX-License-Identifier: BSD-3-Clause
/*
 * In-kernel QRTR name service.
 *
 * Based on the upstream net/qrtr/ns.c (Linux 5.7+), itself a port of the
 * userspace qrtr-ns daemon:
 *   Copyright (c) 2015, Sony Mobile Communications Inc.
 *   Copyright (c) 2013, The Linux Foundation. All rights reserved.
 *   Copyright (c) 2020, Linaro Ltd.
 *
 * Adapted for the CAF 4.19 qrtr.c: servers are kept in plain lists, and the
 * service is a separate built-in object started from its own initcall.
 *
 * This kernel's qrtr.c sends nothing but HELLO to a remote node until the
 * control port (QRTR_PORT_CTRL) is bound, and only says HELLO at all if it
 * is, so without a name service a remote processor such as the modem never
 * completes the IPC router handshake. On 4.4 the IPC router had its name
 * service built in; this restores that without needing a userspace daemon.
 */
#define pr_fmt(fmt) "qrtr-ns: " fmt

#include <linux/init.h>
#include <linux/list.h>
#include <linux/module.h>
#include <linux/net.h>
#include <linux/qrtr.h>
#include <linux/slab.h>
#include <linux/socket.h>
#include <linux/workqueue.h>
#include <net/sock.h>

static struct {
	struct socket *sock;
	struct sockaddr_qrtr bcast_sq;
	struct list_head lookups;
	struct list_head nodes;
	struct workqueue_struct *workqueue;
	struct work_struct work;
	void (*saved_data_ready)(struct sock *sk);
	unsigned int local_node;
} qrtr_ns;

struct qrtr_server_filter {
	unsigned int service;
	unsigned int instance;
	unsigned int ifilter;
};

struct qrtr_lookup {
	unsigned int service;
	unsigned int instance;

	struct sockaddr_qrtr sq;
	struct list_head li;
};

struct qrtr_server {
	unsigned int service;
	unsigned int instance;

	unsigned int node;
	unsigned int port;

	struct list_head li;
};

struct qrtr_ns_node {
	unsigned int id;
	struct list_head servers;
	struct list_head li;
};

static struct qrtr_ns_node *node_get(unsigned int node_id)
{
	struct qrtr_ns_node *node;

	list_for_each_entry(node, &qrtr_ns.nodes, li)
		if (node->id == node_id)
			return node;

	node = kzalloc(sizeof(*node), GFP_KERNEL);
	if (!node)
		return NULL;

	node->id = node_id;
	INIT_LIST_HEAD(&node->servers);
	list_add_tail(&node->li, &qrtr_ns.nodes);

	return node;
}

static struct qrtr_server *server_find(struct qrtr_ns_node *node,
				       unsigned int port)
{
	struct qrtr_server *srv;

	list_for_each_entry(srv, &node->servers, li)
		if (srv->port == port)
			return srv;

	return NULL;
}

static int server_match(const struct qrtr_server *srv,
			const struct qrtr_server_filter *f)
{
	unsigned int ifilter = f->ifilter;

	if (f->service != 0 && srv->service != f->service)
		return 0;
	if (!ifilter && f->instance)
		ifilter = ~0;

	return (srv->instance & ifilter) == f->instance;
}

static int ns_send(struct sockaddr_qrtr *dest, struct qrtr_ctrl_pkt *pkt)
{
	struct msghdr msg = { };
	struct kvec iv = { .iov_base = pkt, .iov_len = sizeof(*pkt) };

	msg.msg_name = (struct sockaddr *)dest;
	msg.msg_namelen = sizeof(*dest);

	return kernel_sendmsg(qrtr_ns.sock, &msg, &iv, 1, sizeof(*pkt));
}

static int service_announce(struct sockaddr_qrtr *dest,
			    struct qrtr_server *srv, bool new)
{
	struct qrtr_ctrl_pkt pkt;
	int ret;

	memset(&pkt, 0, sizeof(pkt));
	pkt.cmd = cpu_to_le32(new ? QRTR_TYPE_NEW_SERVER :
				    QRTR_TYPE_DEL_SERVER);
	pkt.server.service = cpu_to_le32(srv->service);
	pkt.server.instance = cpu_to_le32(srv->instance);
	pkt.server.node = cpu_to_le32(srv->node);
	pkt.server.port = cpu_to_le32(srv->port);

	ret = ns_send(dest, &pkt);
	if (ret < 0)
		pr_err("failed to announce %s service %u:%u to %u:%u: %d\n",
		       new ? "new" : "removed", srv->service, srv->instance,
		       dest->sq_node, dest->sq_port, ret);
	return ret;
}

static void lookup_notify(struct sockaddr_qrtr *to, struct qrtr_server *srv,
			  bool new)
{
	struct qrtr_ctrl_pkt pkt;
	int ret;

	memset(&pkt, 0, sizeof(pkt));
	pkt.cmd = cpu_to_le32(new ? QRTR_TYPE_NEW_SERVER :
				    QRTR_TYPE_DEL_SERVER);
	/* no server: an empty NEW_SERVER marks the end of a lookup's list */
	if (srv) {
		pkt.server.service = cpu_to_le32(srv->service);
		pkt.server.instance = cpu_to_le32(srv->instance);
		pkt.server.node = cpu_to_le32(srv->node);
		pkt.server.port = cpu_to_le32(srv->port);
	}

	ret = ns_send(to, &pkt);
	if (ret < 0)
		pr_err("failed to send lookup notification to %u:%u: %d\n",
		       to->sq_node, to->sq_port, ret);
}

static int announce_servers(struct sockaddr_qrtr *sq)
{
	struct qrtr_ns_node *node;
	struct qrtr_server *srv;
	int ret;

	node = node_get(qrtr_ns.local_node);
	if (!node)
		return 0;

	/* Announce the list of servers registered in this node */
	list_for_each_entry(srv, &node->servers, li) {
		ret = service_announce(sq, srv, true);
		if (ret < 0)
			return ret;
	}

	return 0;
}

static struct qrtr_server *server_add(unsigned int service,
				      unsigned int instance,
				      unsigned int node_id,
				      unsigned int port)
{
	struct qrtr_server *srv, *old;
	struct qrtr_ns_node *node;

	if (!service || !port)
		return NULL;

	node = node_get(node_id);
	if (!node)
		return NULL;

	srv = kzalloc(sizeof(*srv), GFP_KERNEL);
	if (!srv)
		return NULL;

	srv->service = service;
	srv->instance = instance;
	srv->node = node_id;
	srv->port = port;

	/* Replace any old server on the same port */
	old = server_find(node, port);
	if (old) {
		list_del(&old->li);
		kfree(old);
	}
	list_add_tail(&srv->li, &node->servers);

	pr_debug("add server %u:%u at %u:%u\n", service, instance, node_id,
		 port);

	return srv;
}

static void server_del(struct qrtr_ns_node *node, struct qrtr_server *srv,
		       bool bcast)
{
	struct qrtr_lookup *lookup;

	list_del(&srv->li);

	/* Broadcast the removal of local servers */
	if (srv->node == qrtr_ns.local_node && bcast)
		service_announce(&qrtr_ns.bcast_sq, srv, false);

	/* Announce the service's disappearance to observers */
	list_for_each_entry(lookup, &qrtr_ns.lookups, li) {
		if (lookup->service && lookup->service != srv->service)
			continue;
		if (lookup->instance && lookup->instance != srv->instance)
			continue;

		lookup_notify(&lookup->sq, srv, false);
	}

	kfree(srv);
}

static int say_hello(struct sockaddr_qrtr *dest)
{
	struct qrtr_ctrl_pkt pkt;
	int ret;

	memset(&pkt, 0, sizeof(pkt));
	pkt.cmd = cpu_to_le32(QRTR_TYPE_HELLO);

	ret = ns_send(dest, &pkt);
	if (ret < 0)
		pr_err("failed to send hello to %u: %d\n", dest->sq_node, ret);
	return ret;
}

/* Answer the remote's HELLO and announce the servers on the local node */
static int ctrl_cmd_hello(struct sockaddr_qrtr *sq)
{
	int ret;

	ret = say_hello(sq);
	if (ret < 0)
		return ret;

	return announce_servers(sq);
}

/* Tell the local servers about a client leaving */
static int notify_local_servers(struct qrtr_ctrl_pkt *pkt)
{
	struct qrtr_ns_node *local_node;
	struct qrtr_server *srv;
	struct sockaddr_qrtr sq;
	int ret;

	local_node = node_get(qrtr_ns.local_node);
	if (!local_node)
		return 0;

	list_for_each_entry(srv, &local_node->servers, li) {
		sq.sq_family = AF_QIPCRTR;
		sq.sq_node = srv->node;
		sq.sq_port = srv->port;

		ret = ns_send(&sq, pkt);
		if (ret < 0) {
			pr_err("failed to notify %u:%u of cmd %u: %d\n",
			       sq.sq_node, sq.sq_port, le32_to_cpu(pkt->cmd),
			       ret);
			return ret;
		}
	}

	return 0;
}

static int ctrl_cmd_bye(struct sockaddr_qrtr *from)
{
	struct qrtr_server *srv, *tmp;
	struct qrtr_ns_node *node;
	struct qrtr_ctrl_pkt pkt;

	node = node_get(from->sq_node);
	if (!node)
		return -ENOMEM;

	/* Remove all the servers of the node that's gone */
	list_for_each_entry_safe(srv, tmp, &node->servers, li)
		server_del(node, srv, true);

	/* Advertise the removal of this client to all local servers */
	memset(&pkt, 0, sizeof(pkt));
	pkt.cmd = cpu_to_le32(QRTR_TYPE_BYE);
	pkt.client.node = cpu_to_le32(from->sq_node);

	return notify_local_servers(&pkt);
}

static int ctrl_cmd_del_client(struct sockaddr_qrtr *from,
			       unsigned int node_id, unsigned int port)
{
	struct qrtr_lookup *lookup, *tmp;
	struct qrtr_ns_node *node;
	struct qrtr_server *srv;
	struct qrtr_ctrl_pkt pkt;

	/* Don't accept spoofed messages */
	if (from->sq_node != node_id)
		return -EINVAL;

	/* Local DEL_CLIENT messages come from the port being closed */
	if (from->sq_node == qrtr_ns.local_node && from->sq_port != port)
		return -EINVAL;

	/* Remove any lookups by this client */
	list_for_each_entry_safe(lookup, tmp, &qrtr_ns.lookups, li) {
		if (lookup->sq.sq_node != node_id)
			continue;
		if (lookup->sq.sq_port != port)
			continue;

		list_del(&lookup->li);
		kfree(lookup);
	}

	/*
	 * Remove the server on this port, if any. Neighbours remove it
	 * themselves on the DEL_CLIENT qrtr.c broadcasts when the port is
	 * closed, so there's no DEL_SERVER broadcast.
	 */
	node = node_get(node_id);
	if (node) {
		srv = server_find(node, port);
		if (srv)
			server_del(node, srv, false);
	}

	/* Advertise the removal of this client to all local servers */
	memset(&pkt, 0, sizeof(pkt));
	pkt.cmd = cpu_to_le32(QRTR_TYPE_DEL_CLIENT);
	pkt.client.node = cpu_to_le32(node_id);
	pkt.client.port = cpu_to_le32(port);

	return notify_local_servers(&pkt);
}

static int ctrl_cmd_new_server(struct sockaddr_qrtr *from,
			       unsigned int service, unsigned int instance,
			       unsigned int node_id, unsigned int port)
{
	struct qrtr_lookup *lookup;
	struct qrtr_server *srv;
	int ret = 0;

	/* Ignore specified node and port for local servers */
	if (from->sq_node == qrtr_ns.local_node) {
		node_id = from->sq_node;
		port = from->sq_port;
	}

	srv = server_add(service, instance, node_id, port);
	if (!srv)
		return -EINVAL;

	if (srv->node == qrtr_ns.local_node) {
		ret = service_announce(&qrtr_ns.bcast_sq, srv, true);
		if (ret < 0)
			return ret;
	}

	/* Notify any potential lookups about the new server */
	list_for_each_entry(lookup, &qrtr_ns.lookups, li) {
		if (lookup->service && lookup->service != service)
			continue;
		if (lookup->instance && lookup->instance != instance)
			continue;

		lookup_notify(&lookup->sq, srv, true);
	}

	return ret;
}

static int ctrl_cmd_del_server(struct sockaddr_qrtr *from,
			       unsigned int service, unsigned int instance,
			       unsigned int node_id, unsigned int port)
{
	struct qrtr_ns_node *node;
	struct qrtr_server *srv;

	/* Ignore specified node and port for local servers */
	if (from->sq_node == qrtr_ns.local_node) {
		node_id = from->sq_node;
		port = from->sq_port;
	}

	node = node_get(node_id);
	if (!node)
		return -ENOENT;

	srv = server_find(node, port);
	if (!srv)
		return -ENOENT;

	server_del(node, srv, true);
	return 0;
}

static int ctrl_cmd_new_lookup(struct sockaddr_qrtr *from,
			       unsigned int service, unsigned int instance)
{
	struct qrtr_server_filter filter;
	struct qrtr_lookup *lookup;
	struct qrtr_ns_node *node;
	struct qrtr_server *srv;

	/* Accept only local observers */
	if (from->sq_node != qrtr_ns.local_node)
		return -EINVAL;

	lookup = kzalloc(sizeof(*lookup), GFP_KERNEL);
	if (!lookup)
		return -ENOMEM;

	lookup->sq = *from;
	lookup->service = service;
	lookup->instance = instance;
	list_add_tail(&lookup->li, &qrtr_ns.lookups);

	memset(&filter, 0, sizeof(filter));
	filter.service = service;
	filter.instance = instance;

	list_for_each_entry(node, &qrtr_ns.nodes, li) {
		list_for_each_entry(srv, &node->servers, li) {
			if (!server_match(srv, &filter))
				continue;

			lookup_notify(from, srv, true);
		}
	}

	/* Empty notification, to indicate end of listing */
	lookup_notify(from, NULL, true);

	return 0;
}

static void ctrl_cmd_del_lookup(struct sockaddr_qrtr *from,
				unsigned int service, unsigned int instance)
{
	struct qrtr_lookup *lookup, *tmp;

	list_for_each_entry_safe(lookup, tmp, &qrtr_ns.lookups, li) {
		if (lookup->sq.sq_node != from->sq_node)
			continue;
		if (lookup->sq.sq_port != from->sq_port)
			continue;
		if (lookup->service != service)
			continue;
		if (lookup->instance && lookup->instance != instance)
			continue;

		list_del(&lookup->li);
		kfree(lookup);
	}
}

static void qrtr_ns_worker(struct work_struct *work)
{
	const size_t recv_buf_size = 4096;
	const struct qrtr_ctrl_pkt *pkt;
	struct sockaddr_qrtr sq;
	struct msghdr msg = { };
	unsigned int cmd;
	ssize_t msglen;
	void *recv_buf;
	struct kvec iv;
	int ret;

	recv_buf = kzalloc(recv_buf_size, GFP_KERNEL);
	if (!recv_buf)
		return;

	for (;;) {
		msg.msg_name = (struct sockaddr *)&sq;
		msg.msg_namelen = sizeof(sq);
		iv.iov_base = recv_buf;
		iv.iov_len = recv_buf_size;

		msglen = kernel_recvmsg(qrtr_ns.sock, &msg, &iv, 1,
					iv.iov_len, MSG_DONTWAIT);
		if (msglen == -EAGAIN)
			break;

		if (msglen < 0) {
			pr_err("error receiving packet: %zd\n", msglen);
			break;
		}

		if (msglen < sizeof(*pkt)) {
			pr_err("short packet (%zd bytes) from %u:%u\n", msglen,
			       sq.sq_node, sq.sq_port);
			continue;
		}

		pkt = recv_buf;
		cmd = le32_to_cpu(pkt->cmd);
		pr_debug("cmd %u from %u:%u\n", cmd, sq.sq_node, sq.sq_port);

		ret = 0;
		switch (cmd) {
		case QRTR_TYPE_HELLO:
			ret = ctrl_cmd_hello(&sq);
			break;
		case QRTR_TYPE_BYE:
			ret = ctrl_cmd_bye(&sq);
			break;
		case QRTR_TYPE_DEL_CLIENT:
			ret = ctrl_cmd_del_client(&sq,
					le32_to_cpu(pkt->client.node),
					le32_to_cpu(pkt->client.port));
			break;
		case QRTR_TYPE_NEW_SERVER:
			ret = ctrl_cmd_new_server(&sq,
					le32_to_cpu(pkt->server.service),
					le32_to_cpu(pkt->server.instance),
					le32_to_cpu(pkt->server.node),
					le32_to_cpu(pkt->server.port));
			break;
		case QRTR_TYPE_DEL_SERVER:
			ret = ctrl_cmd_del_server(&sq,
					 le32_to_cpu(pkt->server.service),
					 le32_to_cpu(pkt->server.instance),
					 le32_to_cpu(pkt->server.node),
					 le32_to_cpu(pkt->server.port));
			break;
		case QRTR_TYPE_EXIT:
		case QRTR_TYPE_PING:
		case QRTR_TYPE_RESUME_TX:
			break;
		case QRTR_TYPE_NEW_LOOKUP:
			ret = ctrl_cmd_new_lookup(&sq,
					 le32_to_cpu(pkt->server.service),
					 le32_to_cpu(pkt->server.instance));
			break;
		case QRTR_TYPE_DEL_LOOKUP:
			ctrl_cmd_del_lookup(&sq,
				    le32_to_cpu(pkt->server.service),
				    le32_to_cpu(pkt->server.instance));
			break;
		}

		if (ret < 0)
			pr_err("failed while handling cmd %u from %u:%u: %d\n",
			       cmd, sq.sq_node, sq.sq_port, ret);
	}

	kfree(recv_buf);
}

static void qrtr_ns_data_ready(struct sock *sk)
{
	queue_work(qrtr_ns.workqueue, &qrtr_ns.work);
}

static int __init qrtr_ns_init(void)
{
	struct sockaddr_qrtr sq;
	int ret;

	INIT_LIST_HEAD(&qrtr_ns.lookups);
	INIT_LIST_HEAD(&qrtr_ns.nodes);
	INIT_WORK(&qrtr_ns.work, qrtr_ns_worker);

	ret = sock_create_kern(&init_net, AF_QIPCRTR, SOCK_DGRAM,
			       PF_QIPCRTR, &qrtr_ns.sock);
	if (ret < 0) {
		pr_err("can't create socket: %d\n", ret);
		return ret;
	}

	ret = kernel_getsockname(qrtr_ns.sock, (struct sockaddr *)&sq);
	if (ret < 0) {
		pr_err("failed to get socket name: %d\n", ret);
		goto err_sock;
	}

	/* one ordered worker: the lists are only touched from it */
	qrtr_ns.workqueue = alloc_ordered_workqueue("qrtr_ns_handler", 0);
	if (!qrtr_ns.workqueue) {
		ret = -ENOMEM;
		goto err_sock;
	}

	qrtr_ns.saved_data_ready = qrtr_ns.sock->sk->sk_data_ready;
	qrtr_ns.sock->sk->sk_data_ready = qrtr_ns_data_ready;

	sq.sq_port = QRTR_PORT_CTRL;
	qrtr_ns.local_node = sq.sq_node;

	ret = kernel_bind(qrtr_ns.sock, (struct sockaddr *)&sq, sizeof(sq));
	if (ret < 0) {
		pr_err("failed to bind to the control port: %d\n", ret);
		goto err_wq;
	}

	qrtr_ns.bcast_sq.sq_family = AF_QIPCRTR;
	qrtr_ns.bcast_sq.sq_node = QRTR_NODE_BCAST;
	qrtr_ns.bcast_sq.sq_port = QRTR_PORT_CTRL;

	/* catch up on anything that arrived between the bind and now */
	queue_work(qrtr_ns.workqueue, &qrtr_ns.work);

	pr_info("name service running on node %u\n", qrtr_ns.local_node);
	return 0;

err_wq:
	qrtr_ns.sock->sk->sk_data_ready = qrtr_ns.saved_data_ready;
	destroy_workqueue(qrtr_ns.workqueue);
err_sock:
	sock_release(qrtr_ns.sock);
	qrtr_ns.sock = NULL;
	return ret;
}
/*
 * After qrtr.c registers AF_QIPCRTR (postcore_initcall) and before any
 * remote endpoint comes up; transports register from driver probes later.
 */
arch_initcall(qrtr_ns_init);
