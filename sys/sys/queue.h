/*
 * Intrusive linked lists in the style of BSD <sys/queue.h>.
 * Only the LIST (doubly linked, head with one pointer) and TAILQ
 * (doubly linked with tail pointer) families are provided.
 */
#ifndef _SYS_QUEUE_H_
#define _SYS_QUEUE_H_

/* ---------------------------------------------------------------- LIST */

#define LIST_HEAD(name, type)   struct name { struct type *lh_first; }
#define LIST_HEAD_INITIALIZER   { NULL }
#define LIST_ENTRY(type)        struct { struct type *le_next, **le_prev; }

#define LIST_FIRST(head)        ((head)->lh_first)
#define LIST_EMPTY(head)        ((head)->lh_first == NULL)
#define LIST_NEXT(elm, field)   ((elm)->field.le_next)
#define LIST_INIT(head)         ((head)->lh_first = NULL)

#define LIST_FOREACH(var, head, field) \
	for ((var) = LIST_FIRST(head); (var); (var) = LIST_NEXT(var, field))

#define LIST_FOREACH_SAFE(var, head, field, tmp)                          \
	for ((var) = LIST_FIRST(head);                                    \
	     (var) && ((tmp) = LIST_NEXT(var, field), 1); (var) = (tmp))

#define LIST_INSERT_HEAD(head, elm, field) do {                           \
	if (((elm)->field.le_next = (head)->lh_first) != NULL)            \
		(head)->lh_first->field.le_prev = &(elm)->field.le_next;  \
	(head)->lh_first = (elm);                                         \
	(elm)->field.le_prev = &(head)->lh_first;                         \
} while (0)

#define LIST_REMOVE(elm, field) do {                                      \
	if ((elm)->field.le_next != NULL)                                 \
		(elm)->field.le_next->field.le_prev = (elm)->field.le_prev; \
	*(elm)->field.le_prev = (elm)->field.le_next;                     \
} while (0)

/* --------------------------------------------------------------- TAILQ */

#define TAILQ_HEAD(name, type)                                            \
	struct name { struct type *tqh_first, **tqh_last; }
#define TAILQ_HEAD_INITIALIZER(head) { NULL, &(head).tqh_first }
#define TAILQ_ENTRY(type)       struct { struct type *tqe_next, **tqe_prev; }

#define TAILQ_FIRST(head)       ((head)->tqh_first)
#define TAILQ_EMPTY(head)       ((head)->tqh_first == NULL)
#define TAILQ_NEXT(elm, field)  ((elm)->field.tqe_next)

/*
 * Backwards: an entry's tqe_prev (and the head's tqh_last) point at a
 * pointer laid out as the start of a head, whose tqh_last is the one
 * before that.
 */
#define TAILQ_LAST(head, headname)                                        \
	(*(((struct headname *)((head)->tqh_last))->tqh_last))
#define TAILQ_PREV(elm, headname, field)                                  \
	(*(((struct headname *)((elm)->field.tqe_prev))->tqh_last))
#define TAILQ_FOREACH_REVERSE(var, head, headname, field)                 \
	for ((var) = TAILQ_LAST(head, headname); (var);                   \
	     (var) = TAILQ_PREV(var, headname, field))

#define TAILQ_INIT(head) do {                                             \
	(head)->tqh_first = NULL;                                         \
	(head)->tqh_last = &(head)->tqh_first;                            \
} while (0)

#define TAILQ_FOREACH(var, head, field) \
	for ((var) = TAILQ_FIRST(head); (var); (var) = TAILQ_NEXT(var, field))

#define TAILQ_FOREACH_SAFE(var, head, field, tmp)                         \
	for ((var) = TAILQ_FIRST(head);                                   \
	     (var) && ((tmp) = TAILQ_NEXT(var, field), 1); (var) = (tmp))

#define TAILQ_INSERT_HEAD(head, elm, field) do {                          \
	if (((elm)->field.tqe_next = (head)->tqh_first) != NULL)          \
		(head)->tqh_first->field.tqe_prev = &(elm)->field.tqe_next; \
	else                                                              \
		(head)->tqh_last = &(elm)->field.tqe_next;                \
	(head)->tqh_first = (elm);                                        \
	(elm)->field.tqe_prev = &(head)->tqh_first;                       \
} while (0)

#define TAILQ_INSERT_TAIL(head, elm, field) do {                          \
	(elm)->field.tqe_next = NULL;                                     \
	(elm)->field.tqe_prev = (head)->tqh_last;                         \
	*(head)->tqh_last = (elm);                                        \
	(head)->tqh_last = &(elm)->field.tqe_next;                        \
} while (0)

#define TAILQ_INSERT_AFTER(head, listelm, elm, field) do {                \
	if (((elm)->field.tqe_next = (listelm)->field.tqe_next) != NULL)  \
		(elm)->field.tqe_next->field.tqe_prev = &(elm)->field.tqe_next; \
	else                                                              \
		(head)->tqh_last = &(elm)->field.tqe_next;                \
	(listelm)->field.tqe_next = (elm);                                \
	(elm)->field.tqe_prev = &(listelm)->field.tqe_next;               \
} while (0)

#define TAILQ_INSERT_BEFORE(listelm, elm, field) do {                     \
	(elm)->field.tqe_prev = (listelm)->field.tqe_prev;                \
	(elm)->field.tqe_next = (listelm);                                \
	*(listelm)->field.tqe_prev = (elm);                               \
	(listelm)->field.tqe_prev = &(elm)->field.tqe_next;               \
} while (0)

#define TAILQ_REMOVE(head, elm, field) do {                               \
	if ((elm)->field.tqe_next != NULL)                                \
		(elm)->field.tqe_next->field.tqe_prev = (elm)->field.tqe_prev; \
	else                                                              \
		(head)->tqh_last = (elm)->field.tqe_prev;                 \
	*(elm)->field.tqe_prev = (elm)->field.tqe_next;                   \
} while (0)

#endif
