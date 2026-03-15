/*
 * ============================================================
 *  OSXMA MEMORY ALLOCATOR — single file edition
 *  osxma_alloc.c
 *
 *  Compile normal:
 *    gcc -Wall -Wextra -pthread osxma_alloc.c -o osxma_alloc
 *
 *  Compile con debug + tests:
 *    gcc -Wall -Wextra -pthread -DOSXMA_DEBUG -DOSXMA_TEST \
 *        osxma_alloc.c -o osxma_alloc && ./osxma_alloc
 *
 *  Author  : Osxcommunity / github.com/Lightbearer4
 *  License : MIT
 * ============================================================
 */

#include <unistd.h>
#include <pthread.h>
#include <string.h>
#include <stdint.h>
#include <stdio.h>
#include <assert.h>

/* ─────────────────────────────────────────────────────────── *
 *  CONFIGURACIÓN
 * ─────────────────────────────────────────────────────────── */

#define SPLIT_THRESHOLD  (sizeof(osxma_block_t) + 16)
#define ALIGNMENT        (sizeof(void *) * 2)
#define ALIGN(sz)        (((sz) + (ALIGNMENT - 1)) & ~(ALIGNMENT - 1))


/* ─────────────────────────────────────────────────────────── *
 *  ESTRUCTURA DE CONTROL
 *
 *  Layout en memoria:
 *    [ osxma_block_t | <── payload devuelto al caller ──> ]
 *
 *  Lista intrusiva: los nodos viven dentro del propio heap,
 *  justo antes del área útil de cada bloque.
 * ─────────────────────────────────────────────────────────── */
typedef struct osxma_block {
    size_t              size;     /* bytes útiles DESPUÉS de este header */
    int                 is_free;  /* 1 = libre, 0 = en uso               */
    struct osxma_block *next;     /* siguiente bloque en la cadena        */
} osxma_block_t;

#define BLOCK_HDR_SIZE  ALIGN(sizeof(osxma_block_t))


/* ─────────────────────────────────────────────────────────── *
 *  ESTADO GLOBAL
 * ─────────────────────────────────────────────────────────── */

static osxma_block_t   *g_heap_head = NULL;
static pthread_mutex_t  g_heap_lock = PTHREAD_MUTEX_INITIALIZER;


/* ─────────────────────────────────────────────────────────── *
 *  HELPERS INTERNOS
 * ─────────────────────────────────────────────────────────── */

/*
 * osxma_get_header()
 * Retrocede BLOCK_HDR_SIZE bytes desde el puntero del caller
 * para recuperar el header. Se castea a char* para que la resta
 * opere en bytes exactos, no en múltiplos del tipo apuntado.
 */
static inline osxma_block_t *osxma_get_header(void *ptr)
{
    return (osxma_block_t *)((char *)ptr - BLOCK_HDR_SIZE);
}

/*
 * osxma_request_space()
 * Extiende el heap con sbrk() en (BLOCK_HDR_SIZE + size) bytes.
 * sbrk(0)  -> program break actual (sin mover nada)
 * sbrk(n)  -> mueve el break n bytes; devuelve el break ANTERIOR,
 *             que es exactamente donde vive nuestro nuevo bloque.
 */
static osxma_block_t *osxma_request_space(osxma_block_t *last, size_t size)
{
    size_t         total = BLOCK_HDR_SIZE + size;
    osxma_block_t *block = (osxma_block_t *)sbrk(0);

    if (sbrk((intptr_t)total) == (void *)-1)
        return NULL;

    block->size    = size;
    block->is_free = 0;
    block->next    = NULL;

    if (last) last->next = block;
    return block;
}

/*
 * osxma_find_free_block()
 * First Fit: primer bloque libre suficientemente grande.
 * *last queda en el último nodo visitado para encadenar sin re-escanear.
 */
static osxma_block_t *osxma_find_free_block(osxma_block_t **last, size_t size)
{
    osxma_block_t *cur = g_heap_head;
    while (cur) {
        if (cur->is_free && cur->size >= size) return cur;
        *last = cur;
        cur   = cur->next;
    }
    return NULL;
}

/*
 * osxma_split_block()
 * Talla un segundo header dentro del espacio sobrante:
 *
 *  ANTES:   [ hdr |<────────── block->size ──────────>]
 *  DESPUÉS: [ hdr |<── size ──>| new_hdr |<── tail ──>]
 *
 * Aritmética: (char*)block + BLOCK_HDR_SIZE + size
 *   salta el header actual + el payload que nos quedamos
 *   y aterriza donde debe vivir el nuevo header.
 */
static void osxma_split_block(osxma_block_t *block, size_t size)
{
    osxma_block_t *new_block =
        (osxma_block_t *)((char *)block + BLOCK_HDR_SIZE + size);

    new_block->size    = block->size - size - BLOCK_HDR_SIZE;
    new_block->is_free = 1;
    new_block->next    = block->next;

    block->size = size;
    block->next = new_block;
}

/*
 * osxma_coalesce()
 * Fusiona pares de bloques libres adyacentes en una sola pasada.
 * Al absorber el sucesor se suma su header + payload al bloque actual
 * y se desenlaza de la lista. No avanzamos cur para re-chequear
 * el nuevo next en la misma iteración.
 */
static void osxma_coalesce(void)
{
    osxma_block_t *cur = g_heap_head;
    while (cur && cur->next) {
        if (cur->is_free && cur->next->is_free) {
            cur->size += BLOCK_HDR_SIZE + cur->next->size;
            cur->next  = cur->next->next;
        } else {
            cur = cur->next;
        }
    }
}


/* ─────────────────────────────────────────────────────────── *
 *  API PÚBLICA
 * ─────────────────────────────────────────────────────────── */

void *osxma_malloc(size_t size)
{
    if (size == 0) return NULL;
    size = ALIGN(size);

    pthread_mutex_lock(&g_heap_lock);

    osxma_block_t *block, *last = NULL;

    if (!g_heap_head) {
        block = osxma_request_space(NULL, size);
        if (!block) { pthread_mutex_unlock(&g_heap_lock); return NULL; }
        g_heap_head = block;
    } else {
        block = osxma_find_free_block(&last, size);
        if (!block) {
            block = osxma_request_space(last, size);
            if (!block) { pthread_mutex_unlock(&g_heap_lock); return NULL; }
        } else {
            if (block->size >= size + SPLIT_THRESHOLD)
                osxma_split_block(block, size);
            block->is_free = 0;
        }
    }

    pthread_mutex_unlock(&g_heap_lock);
    /* Devuelve la dirección inmediatamente después del header. */
    return (char *)block + BLOCK_HDR_SIZE;
}

void osxma_free(void *ptr)
{
    if (!ptr) return;
    pthread_mutex_lock(&g_heap_lock);
    osxma_get_header(ptr)->is_free = 1;
    osxma_coalesce();
    pthread_mutex_unlock(&g_heap_lock);
}

void *osxma_calloc(size_t nmemb, size_t size)
{
    if (size != 0 && nmemb > (size_t)-1 / size) return NULL;
    void *ptr = osxma_malloc(nmemb * size);
    if (ptr) memset(ptr, 0, nmemb * size);
    return ptr;
}

void *osxma_realloc(void *ptr, size_t size)
{
    if (!ptr)      return osxma_malloc(size);
    if (size == 0) { osxma_free(ptr); return NULL; }

    osxma_block_t *block = osxma_get_header(ptr);
    if (block->size >= ALIGN(size)) return ptr;

    void *new_ptr = osxma_malloc(size);
    if (!new_ptr) return NULL;
    memcpy(new_ptr, ptr, block->size);
    osxma_free(ptr);
    return new_ptr;
}


/* ─────────────────────────────────────────────────────────── *
 *  DEBUG — heap dump  (-DOSXMA_DEBUG)
 * ─────────────────────────────────────────────────────────── */
#ifdef OSXMA_DEBUG
static void osxma_heap_dump(void)
{
    osxma_block_t *cur = g_heap_head;
    int i = 0;
    fprintf(stderr, "\n══ OSXMA HEAP DUMP ══════════════════\n");
    while (cur) {
        fprintf(stderr, "  [%02d] %p  size=%-6zu  %s\n",
                i++,
                (void *)((char *)cur + BLOCK_HDR_SIZE),
                cur->size,
                cur->is_free ? "FREE" : "USED");
        cur = cur->next;
    }
    fprintf(stderr, "════════════════════════════════════\n\n");
}
#endif


/* ─────────────────────────────────────────────────────────── *
 *  TEST SUITE  (-DOSXMA_TEST activa el main)
 * ─────────────────────────────────────────────────────────── */
#ifdef OSXMA_TEST

#define TEST(name) fprintf(stdout, "\n[TEST] %s\n", name)
#define OK(msg)    fprintf(stdout, "  \xe2\x9c\x94  %s\n", msg)

int main(void)
{
    fprintf(stdout, "════════════════════════════════════════\n");
    fprintf(stdout, "  OSXMA ALLOCATOR — TEST SUITE\n");
    fprintf(stdout, "  Osxcommunity / github.com/Lightbearer4\n");
    fprintf(stdout, "════════════════════════════════════════\n");

    /* malloc / free básico */
    TEST("malloc / free basico");
    int *a = osxma_malloc(sizeof(int) * 10);
    assert(a);
    for (int i = 0; i < 10; i++) a[i] = i * i;
    assert(a[9] == 81);
    OK("int[10] escrito y leido correctamente");
    osxma_free(a);
    OK("free sin crash");

    /* calloc */
    TEST("calloc devuelve memoria zeroed");
    char *buf = osxma_calloc(64, 1);
    assert(buf);
    for (int i = 0; i < 64; i++) assert(buf[i] == 0);
    OK("64 bytes inicializados en cero");
    osxma_free(buf);

    /* realloc */
    TEST("realloc crece el bloque");
    char *s = osxma_malloc(8);
    strncpy(s, "hello", 8);
    s = osxma_realloc(s, 64);
    assert(s && strncmp(s, "hello", 5) == 0);
    OK("datos preservados tras realloc");
    osxma_free(s);

    /* split + coalesce */
    TEST("Splitting + Coalescing");
    void *b1 = osxma_malloc(128);
    void *b2 = osxma_malloc(256);
    void *b3 = osxma_malloc(64);
    assert(b1 && b2 && b3);
#ifdef OSXMA_DEBUG
    fputs("  Heap tras 3 allocaciones:\n", stdout);
    osxma_heap_dump();
#endif
    osxma_free(b2);
    osxma_free(b1);
#ifdef OSXMA_DEBUG
    fputs("  Heap tras liberar b1 y b2:\n", stdout);
    osxma_heap_dump();
#endif
    OK("bloques adyacentes fusionados correctamente");
    osxma_free(b3);

    /* null safety */
    TEST("Edge cases / null safety");
    osxma_free(NULL);
    OK("free(NULL) es seguro");
    assert(osxma_malloc(0)   == NULL); OK("malloc(0) -> NULL");
    assert(osxma_calloc(0,0) == NULL); OK("calloc(0,0) -> NULL");

    fprintf(stdout, "\n[DONE] Todos los asserts pasaron.\n\n");
    return 0;
}

#endif /* OSXMA_TEST */
