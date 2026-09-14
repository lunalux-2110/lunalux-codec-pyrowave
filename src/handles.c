/* The live-handle registry. See the note in internal.h for why this exists
 * rather than a magic word inside the allocation. */

#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#include "internal.h"

typedef struct entry
{
	void *handle;
	llp_kind kind;
} entry;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static entry *g_entries;
static size_t g_count;
static size_t g_capacity;

bool llp_handle_register(void *handle, llp_kind kind)
{
	if (!handle)
		return false;

	pthread_mutex_lock(&g_lock);
	if (g_count == g_capacity)
	{
		size_t next = g_capacity ? g_capacity * 2 : 8;
		entry *grown = realloc(g_entries, next * sizeof(*grown));
		if (!grown)
		{
			pthread_mutex_unlock(&g_lock);
			return false;
		}
		g_entries = grown;
		g_capacity = next;
	}
	g_entries[g_count].handle = handle;
	g_entries[g_count].kind = kind;
	g_count++;
	pthread_mutex_unlock(&g_lock);
	return true;
}

bool llp_handle_valid(const void *handle, llp_kind kind)
{
	if (!handle)
		return false;

	bool found = false;
	pthread_mutex_lock(&g_lock);
	for (size_t i = 0; i < g_count; i++)
	{
		if (g_entries[i].handle == handle && g_entries[i].kind == kind)
		{
			found = true;
			break;
		}
	}
	pthread_mutex_unlock(&g_lock);
	return found;
}

bool llp_handle_unregister(void *handle, llp_kind kind)
{
	if (!handle)
		return false;

	bool found = false;
	pthread_mutex_lock(&g_lock);
	for (size_t i = 0; i < g_count; i++)
	{
		if (g_entries[i].handle == handle && g_entries[i].kind == kind)
		{
			g_entries[i] = g_entries[g_count - 1];
			g_count--;
			found = true;
			break;
		}
	}
	pthread_mutex_unlock(&g_lock);
	return found;
}
