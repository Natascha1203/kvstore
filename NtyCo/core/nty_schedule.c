/*
 *  Author : WangBoJing , email : 1989wangbojing@gmail.com
 *
 *  Copyright Statement:
 *  --------------------
 *  This software is protected by Copyright and the information contained
 *  herein is confidential. The software may not be copied and the information
 *  contained herein may not be used or disclosed except with the written
 *  permission of Author. (C) 2017
 *
 *

****       *****                                      *****
  ***        *                                       **    ***
  ***        *         *                            *       **
  * **       *         *                           **        **
  * **       *         *                          **          *
  *  **      *        **                          **          *
  *  **      *       ***                          **
  *   **     *    ***********    *****    *****  **                   ****
  *   **     *        **           **      **    **                 **    **
  *    **    *        **           **      *     **                 *      **
  *    **    *        **            *      *     **                **      **
  *     **   *        **            **     *     **                *        **
  *     **   *        **             *    *      **               **        **
  *      **  *        **             **   *      **               **        **
  *      **  *        **             **   *      **               **        **
  *       ** *        **              *  *       **               **        **
  *       ** *        **              ** *        **          *   **        **
  *        ***        **               * *        **          *   **        **
  *        ***        **     *         **          *         *     **      **
  *         **        **     *         **          **       *      **      **
  *         **         **   *          *            **     *        **    **
*****        *          ****           *              *****           ****
                                       *
                                      *
                                  *****
                                  ****



 *
 */

#include "nty_coroutine.h"

/* 说明：
 * 本文件实现协程调度器（nty_schedule）的核心逻辑，包括：
 * - 睡眠红黑树 sleeping：按唤醒时间排序的协程集合
 * - 等待红黑树 waiting：等待某 fd/事件 的协程集合
 * - ready 队列：可立即运行的协程
 * - epoll 集成：等待 IO 事件并将对应协程从 waiting 唤醒到 ready
 * - 调度主循环：轮询 expired(到期睡眠)、ready(就绪)、epoll(waiting->ready)
 *
 * 与头文件配套的外部函数/宏：
 *  - RB_* / TAILQ_* / LIST_*：来自 nty_tree.h / nty_queue.h 的容器宏
 *  - nty_coroutine_resume / _yield / _free：在其它源码中实现的上下文切换与回收
 *  - nty_epoller_*：对 epoll 的封装
 */

#define FD_KEY(f,e) (((int64_t)(f) << (sizeof(int32_t) * 8)) | e)
#define FD_EVENT(f) ((int32_t)(f))
#define FD_ONLY(f) ((f) >> ((sizeof(int32_t) * 8)))

/* 睡眠节点比较函数
 * 比较两个协程按其 sleep_usecs（唤醒时间点，调度器启动起的相对微秒）大小排序
 * 返回 -1/0/1 用于红黑树 RB_* 宏
 */
static inline int nty_coroutine_sleep_cmp(nty_coroutine *co1, nty_coroutine *co2) {
	if (co1->sleep_usecs < co2->sleep_usecs) {
		return -1;
	}
	if (co1->sleep_usecs == co2->sleep_usecs) {
		return 0;
	}
	return 1;
}

/* 等待节点比较函数
 * waiting 树用于按“等待的 fd（或复合键）”排序，方便查找/删除
 * 这里在 CANCEL_FD_WAIT_UINT64 模式下仅使用 co->fd 做排序键
 */
static inline int nty_coroutine_wait_cmp(nty_coroutine *co1, nty_coroutine *co2) {
#if CANCEL_FD_WAIT_UINT64
	if (co1->fd < co2->fd) return -1;
	else if (co1->fd == co2->fd) return 0;
	else return 1;
#else
	if (co1->fd_wait < co2->fd_wait) {
		return -1;
	}
	if (co1->fd_wait == co2->fd_wait) {
		return 0;
	}
#endif
	return 1;
}

/* 基于上述比较器生成两棵红黑树的节点操作函数：
 * - sleeping：按唤醒时间排序
 * - waiting：按 fd（或复合键）排序
 */
RB_GENERATE(_nty_coroutine_rbtree_sleep, _nty_coroutine, sleep_node, nty_coroutine_sleep_cmp);
RB_GENERATE(_nty_coroutine_rbtree_wait, _nty_coroutine, wait_node, nty_coroutine_wait_cmp);

/* 将协程 co 调度为“睡眠 msecs 毫秒”
 * 1) 若 co 已在 sleeping 树中，先移除（避免重复）
 * 2) 计算唤醒时间 co->sleep_usecs = (now - sched->birth) + usecs
 * 3) 尝试插入 sleeping 树，若键冲突（时间点相同）微调 +1 再插入
 * 4) 设置状态位 SLEEPING
 * 注意：函数本身不主动 yield，调用方通常会在之后 yield
 */
void nty_schedule_sched_sleepdown(nty_coroutine *co, uint64_t msecs) {
	uint64_t usecs = msecs * 1000u;

	/* 如果已在 sleeping 树，先移除 */
	nty_coroutine *co_tmp = RB_FIND(_nty_coroutine_rbtree_sleep, &co->sched->sleeping, co);
	if (co_tmp != NULL) {
		RB_REMOVE(_nty_coroutine_rbtree_sleep, &co->sched->sleeping, co_tmp);
	}

	/* 计算相对唤醒时间戳：以调度器 birth 为零点 */
	co->sleep_usecs = nty_coroutine_diff_usecs(co->sched->birth, nty_coroutine_usec_now()) + usecs;

	/* 插入 sleeping 树；若冲突（极少见），sleep_usecs++ 重试 */
	while (msecs) {
		co_tmp = RB_INSERT(_nty_coroutine_rbtree_sleep, &co->sched->sleeping, co);
		if (co_tmp) {
			printf("1111 sleep_usecs %"PRIu64"\n", co->sleep_usecs);
			co->sleep_usecs ++;
			continue;
		}
		co->status |= BIT(NTY_COROUTINE_STATUS_SLEEPING);
		break;
	}

	// 注意：不在这里 yield。调用者（比如 nty_coroutine_sleep）会负责让出。
}

/* 从 sleeping 树中解除 co 的睡眠态（若还在睡眠）
 * - 从树中移除
 * - 清除 SLEEPING/EXPIRED，置 READY
 */
void nty_schedule_desched_sleepdown(nty_coroutine *co) {
	if (co->status & BIT(NTY_COROUTINE_STATUS_SLEEPING)) {
		RB_REMOVE(_nty_coroutine_rbtree_sleep, &co->sched->sleeping, co);

		co->status &= CLEARBIT(NTY_COROUTINE_STATUS_SLEEPING);
		co->status |= BIT(NTY_COROUTINE_STATUS_READY);
		co->status &= CLEARBIT(NTY_COROUTINE_STATUS_EXPIRED);
	}
}

/* 在 waiting 树中按 fd 查找等待中的协程（不移除）
 * - 构造临时“key 协程”，仅设置 fd 字段
 * - 找到后清 co->status（注意：这里把 status 清 0 的副作用，沿用原始代码）
 * 返回：找到的协程指针或 NULL
 */
nty_coroutine *nty_schedule_search_wait(int fd) {
	nty_coroutine find_it = {0};
	find_it.fd = fd;

	nty_schedule *sched = nty_coroutine_get_sched();

	nty_coroutine *co = RB_FIND(_nty_coroutine_rbtree_wait, &sched->waiting, &find_it);
	co->status = 0;

	return co;
}

/* 将等待某 fd 的协程从 waiting 树中取出（解除等待）
 * - 查找并 RB_REMOVE
 * - 清空 status
 * - 同时确保不处于睡眠态（调用 desched_sleepdown）
 * 返回：找到并移除的协程（可能为 NULL，但代码里假定找到后使用）
 */
nty_coroutine* nty_schedule_desched_wait(int fd) {

	nty_coroutine find_it = {0};
	find_it.fd = fd;

	nty_schedule *sched = nty_coroutine_get_sched();

	nty_coroutine *co = RB_FIND(_nty_coroutine_rbtree_wait, &sched->waiting, &find_it);
	if (co != NULL) {
		RB_REMOVE(_nty_coroutine_rbtree_wait, &co->sched->waiting, co);
	}
	co->status = 0;
	nty_schedule_desched_sleepdown(co);

	return co;
}

/* 将协程 co 调度为“等待 fd 的某类事件（POLLIN/POLLOUT），并设置超时 timeout(ms)”
 * - 防御：若已处于 WAIT_{READ,WRITE} 状态则断言
 * - 设置状态位 WAIT_READ 或 WAIT_WRITE
 * - 保存 fd 与事件掩码 co->events，并插入 waiting 树
 * - 若 timeout == 1，直接返回（可能表示“无限/特殊错误”，沿用原有逻辑）
 * - 否则把协程同时放入 sleeping 树（用作等待超时），之后调用方会 yield
 */
void nty_schedule_sched_wait(nty_coroutine *co, int fd, unsigned short events, uint64_t timeout) {

	if (co->status & BIT(NTY_COROUTINE_STATUS_WAIT_READ) ||
		co->status & BIT(NTY_COROUTINE_STATUS_WAIT_WRITE)) {
		printf("Unexpected event. lt id %"PRIu64" fd %"PRId32" already in %"PRId32" state\n",
            co->id, co->fd, co->status);
		assert(0);
	}

	if (events & POLLIN) {
		co->status |= NTY_COROUTINE_STATUS_WAIT_READ;
	} else if (events & POLLOUT) {
		co->status |= NTY_COROUTINE_STATUS_WAIT_WRITE;
	} else {
		printf("events : %d\n", events);
		assert(0);
	}

	co->fd = fd;
	co->events = events;
	nty_coroutine *co_tmp = RB_INSERT(_nty_coroutine_rbtree_wait, &co->sched->waiting, co);

	assert(co_tmp == NULL);

	// printf("timeout --> %"PRIu64"\n", timeout);
	if (timeout == 1) return; // 保留原始特殊值处理（疑似“无限等待/错误占位”）

	/* 同时加入睡眠树以支持超时唤醒 */
	nty_schedule_sched_sleepdown(co, timeout);
}

/* 取消协程 co 的等待（从 waiting 树移除） */
void nty_schedule_cancel_wait(nty_coroutine *co) {
	RB_REMOVE(_nty_coroutine_rbtree_wait, &co->sched->waiting, co);
}

/* 释放调度器：关闭 epoll/eventfd，释放共享栈与调度器自身
 * 并清空 TLS 上的调度器指针
 */
void nty_schedule_free(nty_schedule *sched) {
	if (sched->poller_fd > 0) {
		close(sched->poller_fd);
	}
	if (sched->eventfd > 0) {
		close(sched->eventfd);
	}
	if (sched->stack != NULL) {
		free(sched->stack);
	}

	free(sched);

	assert(pthread_setspecific(global_sched_key, NULL) == 0);
}

/* 创建并初始化当前线程的调度器
 * - 若 stack_size 非 0，用作共享栈大小（ucontext 路径）
 * - 创建 epoll 并注册内部触发器（nty_epoller_ev_register_trigger）
 * - 分配共享栈（ucontext 路径下 posix_memalign）
 * - 初始化 sleeping/waiting/ready/defer/busy 容器
 * - 将 sched 写入 TLS（global_sched_key）
 * 返回：0 成功；负数表示失败
 */
int nty_schedule_create(int stack_size) {

	int sched_stack_size = stack_size ? stack_size : NTY_CO_MAX_STACKSIZE;

	nty_schedule *sched = (nty_schedule*)calloc(1, sizeof(nty_schedule));
	if (sched == NULL) {
		printf("Failed to initialize scheduler\n");
		return -1;
	}

	assert(pthread_setspecific(global_sched_key, sched) == 0);

	sched->poller_fd = nty_epoller_create();
	if (sched->poller_fd == -1) {
		printf("Failed to initialize epoller\n");
		nty_schedule_free(sched);
		return -2;
	}

	/* 注册内部事件触发器（如 eventfd），供跨线程/异步投递唤醒使用 */
	nty_epoller_ev_register_trigger();

	sched->stack_size = sched_stack_size;
	sched->page_size = getpagesize();

#ifdef _USE_UCONTEXT
	/* ucontext 路径：为共享栈分配对齐内存 */
	int ret = posix_memalign(&sched->stack, sched->page_size, sched->stack_size);
	assert(ret == 0);
#else
	/* 自定义汇编路径：调度器自身不需要共享栈 */
	sched->stack = NULL;
	bzero(&sched->ctx, sizeof(nty_cpu_ctx));
#endif

	sched->spawned_coroutines = 0;
	sched->default_timeout = 3000000u; /* 缺省超时（微秒） */

	/* 初始化两棵红黑树与队列/链表 */
	RB_INIT(&sched->sleeping);
	RB_INIT(&sched->waiting);

	sched->birth = nty_coroutine_usec_now();

	TAILQ_INIT(&sched->ready);
	TAILQ_INIT(&sched->defer);
	LIST_INIT(&sched->busy);

	/* 注意：原代码未显式 return 0，这里保持一致；编译器可能告警 */
}

/* 从 sleeping 树中取出“到期协程”
 * - 若当前最小唤醒时间 <= now，移除并返回该协程
 * - 否则返回 NULL
 */
static nty_coroutine *nty_schedule_expired(nty_schedule *sched) {

	uint64_t t_diff_usecs = nty_coroutine_diff_usecs(sched->birth, nty_coroutine_usec_now());
	nty_coroutine *co = RB_MIN(_nty_coroutine_rbtree_sleep, &sched->sleeping);
	if (co == NULL) return NULL;

	if (co->sleep_usecs <= t_diff_usecs) {
		RB_REMOVE(_nty_coroutine_rbtree_sleep, &co->sched->sleeping, co);
		return co;
	}
	return NULL;
}

/* 判断调度器是否“空闲完成”
 * - waiting/busy/sleeping/ready 全部为空则返回 1
 */
static inline int nty_schedule_isdone(nty_schedule *sched) {
	return (RB_EMPTY(&sched->waiting) &&
		LIST_EMPTY(&sched->busy) &&
		RB_EMPTY(&sched->sleeping) &&
		TAILQ_EMPTY(&sched->ready));
}

/* 计算下一次 epoll_wait 的超时时间（微秒）
 * - 若无 sleeping 协程，返回默认超时
 * - 否则返回距离最早唤醒时间的剩余微秒数（若已到期则返回 0）
 */
static uint64_t nty_schedule_min_timeout(nty_schedule *sched) {
	uint64_t t_diff_usecs = nty_coroutine_diff_usecs(sched->birth, nty_coroutine_usec_now());
	uint64_t min = sched->default_timeout;

	nty_coroutine *co = RB_MIN(_nty_coroutine_rbtree_sleep, &sched->sleeping);
	if (!co) return min;

	min = co->sleep_usecs;
	if (min > t_diff_usecs) {
		return min - t_diff_usecs;
	}

	return 0;
}

/* 进行一次 epoll 轮询
 * - 根据 sleeping 的最近唤醒时间设置 epoll_wait 的超时（timespec）
 * - 若 ready 非空，则无需阻塞等待，直接返回 0
 * - 调用 nty_epoller_wait(t)，结果记录在 sched->num_new_events
 * 返回：0 表示流程正常（实际 nready 在 sched->num_new_events）
 */
static int nty_schedule_epoll(nty_schedule *sched) {

	sched->num_new_events = 0;

	struct timespec t = {0, 0};
	uint64_t usecs = nty_schedule_min_timeout(sched);
	if (usecs && TAILQ_EMPTY(&sched->ready)) {
		/* 设置阻塞等待的超时。注意 tv_sec/tv_nsec 的微秒换算 */
		t.tv_sec = usecs / 1000000u;
		if (t.tv_sec != 0) {
			t.tv_nsec = (usecs % 1000u) * 1000u;
		} else {
			t.tv_nsec = usecs * 1000u;
		}
	} else {
		/* 有 ready 协程，不阻塞 epoll，直接返回 */
		return 0;
	}

	int nready = 0;
	while (1) {
		nready = nty_epoller_wait(t);
		if (nready == -1) {
			if (errno == EINTR) continue;  /* 被信号中断则重试 */
			else assert(0);                /* 其它错误不期望发生 */
		}
		break;
	}

	sched->nevents = 0;
	sched->num_new_events = nready;

	return 0;
}

/* 调度器主循环
 * 三阶段轮转：
 * 1) 处理到期睡眠（sleeping -> 直接 resume 运行；resume 内部可能把协程再次挂起等）
 * 2) 处理 ready 队列（FIFO 依次取出并 resume；遇到 FDEOF 的协程回收）
 * 3) epoll 轮询 IO（waiting 中的协程根据 fd 事件 -> resume）
 * 直到 waiting/busy/sleeping/ready 全为空，释放调度器并退出
 */
void nty_schedule_run(void) {

	nty_schedule *sched = nty_coroutine_get_sched();
	if (sched == NULL) return;

	while (!nty_schedule_isdone(sched)) {

		/* 1. 处理到期睡眠：从 sleeping 取最早到期的协程，立即 resume */
		nty_coroutine *expired = NULL;
		while ((expired = nty_schedule_expired(sched)) != NULL) {
			nty_coroutine_resume(expired);
		}

		/* 2. 处理 ready 队列：FIFO 运行已就绪协程
		 * 使用 last_co_ready 作为“本轮终止标记”，防止在 resume 期间 ready 被追加时出现无限循环
		 */
		nty_coroutine *last_co_ready = TAILQ_LAST(&sched->ready, _nty_coroutine_queue);
		while (!TAILQ_EMPTY(&sched->ready)) {
			nty_coroutine *co = TAILQ_FIRST(&sched->ready);
			TAILQ_REMOVE(&co->sched->ready, co, ready_next);

			/* 若协程已标记 FDEOF（例如对端关闭），直接回收 */
			if (co->status & BIT(NTY_COROUTINE_STATUS_FDEOF)) {
				nty_coroutine_free(co);
				break;
			}

			/* 切换到协程执行；协程内部可能：
			 * - 结束（EXITED）并被回收
			 * - 再次挂到 waiting/sleeping
			 * - 主动让出后重新入 ready
			 */
			nty_coroutine_resume(co);

			/* 防止本轮内无限处理：到达原先队尾即结束本轮 */
			if (co == last_co_ready) break;
		}

		/* 3. 处理 IO 事件：根据最近到期时间决定是否阻塞等待
		 *    将 epoll 返回的 fd 对应的协程从 waiting 中找出并 resume
		 */
		nty_schedule_epoll(sched);
		while (sched->num_new_events) {
			int idx = --sched->num_new_events;
			struct epoll_event *ev = sched->eventlist + idx;

			int fd = ev->data.fd;
			int is_eof = ev->events & EPOLLHUP;   /* 挂起/对端关闭 */
			if (is_eof) errno = ECONNRESET;

			/* 从 waiting 树里找到等待这个 fd 的协程 */
			nty_coroutine *co = nty_schedule_search_wait(fd);
			if (co != NULL) {
				if (is_eof) {
					co->status |= BIT(NTY_COROUTINE_STATUS_FDEOF);
				}
				/* resume 后该协程会从 IO 等待点继续执行 */
				nty_coroutine_resume(co);
			}

			is_eof = 0;
		}
	}

	/* 所有集合都为空，释放调度器并退出 */
	nty_schedule_free(sched);

	return;
}
