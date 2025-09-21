#include <stdio.h>
#include <stdlib.h>
#include <stdbool.h>
#include <string.h>   // ★ 需要 strdup, strcmp
#include "kvstore.h"

#define MAX_LEVEL 6

// typedef struct Node {
//     char* key;              // ★ key 改为字符串
//     char* value;            // ★ value 改为字符串
//     struct Node** forward;
// } Node;

// typedef struct SkipList {
//     int level;
//     skipnode_t* header;
// } SkipList;

SkipList global_skip; 

skipnode_t* createNode(int level, const char* key, const char* value) {
    skipnode_t* newNode = (skipnode_t*)malloc(sizeof(skipnode_t));
    newNode->key = key ? strdup(key) : NULL;      // ★ 拷贝字符串
    newNode->value = value ? strdup(value) : NULL;
    newNode->forward = (skipnode_t**)malloc((level + 1) * sizeof(skipnode_t*));
    return newNode;
}

int kvs_skip_create(SkipList* skipList) {
    //skipList = (SkipList*)malloc(sizeof(SkipList));
    if(!skipList){
        return -1;
    }
    skipList->level = 0;
    skipList->header = createNode(MAX_LEVEL, NULL, NULL); // ★ header 无 key/value
    for (int i = 0; i <= MAX_LEVEL; ++i) {
        skipList->header->forward[i] = NULL;
    }
    if(skipList==NULL || skipList->header==NULL){
        return -1;
    }
    return 0;
}

int randomLevel() {
    int level = 0;
    while (rand() < RAND_MAX / 2 && level < MAX_LEVEL)
        level++;
    return level;
}

int kvs_skip_set(SkipList* skipList, const char* key, const char* value) {
    skipnode_t* update[MAX_LEVEL + 1];
    skipnode_t* current = skipList->header;

    for (int i = skipList->level; i >= 0; --i) {
        while (current->forward[i] != NULL && strcmp(current->forward[i]->key, key) < 0)
            current = current->forward[i];
        update[i] = current;
    }

    current = current->forward[0];

    if (current == NULL || strcmp(current->key, key) != 0) {
        int level = randomLevel();

        if (level > skipList->level) {
            for (int i = skipList->level + 1; i <= level; ++i)
                update[i] = skipList->header;
            skipList->level = level;
        }

        skipnode_t* newNode = createNode(level, key, value);

        for (int i = 0; i <= level; ++i) {
            newNode->forward[i] = update[i]->forward[i];
            update[i]->forward[i] = newNode;
        }

        printf("Inserted key %s\n", key);
        return 0;
    } else {
        printf("Key %s already exists\n", key);
        return 1;
    }
}

void display(SkipList* skipList) {
    printf("Skip List:\n");
    for (int i = 0; i <= skipList->level; ++i) {
        skipnode_t* node = skipList->header->forward[i];
        printf("Level %d: ", i);
        while (node != NULL) {
            printf("(%s,%s) ", node->key, node->value);
            node = node->forward[i];
        }
        printf("\n");
    }
}

char* kvs_skip_get(SkipList* skipList, const char* key) {
    skipnode_t* current = skipList->header;
    for (int i = skipList->level; i >= 0; --i) {
        while (current->forward[i] != NULL && strcmp(current->forward[i]->key, key) < 0)
            current = current->forward[i];
    }

    current = current->forward[0];

    if (current && strcmp(current->key, key) == 0) {
        printf("Key %s found with value %s\n", key, current->value);
        return current->value;
    } else {
        printf("Key %s not found\n", key);
        return NULL;
    }
}

int kvs_skip_del(SkipList* skipList, const char* key) {
    skipnode_t* update[MAX_LEVEL + 1];
    skipnode_t* current = skipList->header;

    for (int i = skipList->level; i >= 0; --i) {
        while (current->forward[i] != NULL && strcmp(current->forward[i]->key, key) < 0) 
            current = current->forward[i];
        update[i] = current;
    }

    current = current->forward[0];
    if (current == NULL || strcmp(current->key, key) != 0) {
        return 1; // 不存在
    }

    for (int i = 0; i <= skipList->level; ++i) {
        if (update[i]->forward[i] == current) {
            update[i]->forward[i] = current->forward[i];
        }
    }

    if (current->key) free(current->key);
    if (current->value) free(current->value);
    free(current->forward);
    free(current);

    while (skipList->level > 0 && skipList->header->forward[skipList->level] == NULL) {
        skipList->level--;
    }

    return 0;
}


int kvs_skip_mod(SkipList* skipList, const char* key, const char* value) {
    if (!skipList || !skipList->header || !key || !value) {
        return 1; // 视作失败/未找到
    }

    skipnode_t* cur = skipList->header;

    // 按跳表查找路径从顶层往下走到第 0 层
    for (int i = skipList->level; i >= 0; --i) {
        while (cur->forward[i] && strcmp(cur->forward[i]->key, key) < 0) {
            cur = cur->forward[i];
        }
    }

    cur = cur->forward[0];  // 可能的命中节点

    if (!cur || strcmp(cur->key, key) != 0) {
        return 1; // 未找到
    }

    // 如果新旧相同，直接认为成功
    if (cur->value && strcmp(cur->value, value) == 0) {
        return 0;
    }

    // 复制新值并替换（你的实现中 value 使用 strdup 分配）
    char* nv = strdup(value);
    if (!nv) {
        return 1; // 内存分配失败也按失败处理
    }
    if (cur->value) free(cur->value);
    cur->value = nv;

    return 0;
}


void kvs_skip_destroy(SkipList* skipList) {
    if (!skipList) return;

    skipnode_t* current = skipList->header->forward[0];
    while (current) {
        skipnode_t* next = current->forward[0];  // 下一个节点（最底层链） 
        if (current->key) free(current->key);
        if (current->value) free(current->value);
        free(current->forward);
        free(current);
        current = next;
    }

    // 释放 header
    free(skipList->header->forward);
    free(skipList->header);

    // 释放 SkipList 结构体本身
    free(skipList);
}

int kvs_skip_exist(SkipList* skipList, const char* key) {
    if (!skipList || !skipList->header || !key) {
        return 1;  // 认为不存在
    }

    skipnode_t* current = skipList->header;

    // 从最高层往下走
    for (int i = skipList->level; i >= 0; --i) {
        while (current->forward[i] && strcmp(current->forward[i]->key, key) < 0) {
            current = current->forward[i];
        }
    }

    current = current->forward[0];

    if (current && strcmp(current->key, key) == 0) {
        return 0;  // 找到
    } else {
        return 1;  // 未找到
    }
}

# if 0

int main() {
    SkipList* skipList = (SkipList*)malloc(sizeof(SkipList));
    if(kvs_skip_create(skipList)!=0){
        return 0;
    }

    kvs_skip_set(skipList, "3", "thirty");
    kvs_skip_set(skipList, "6", "sixty");
    kvs_skip_set(skipList, "2", "twenty");
    kvs_skip_set(skipList, "4", "forty");

    display(skipList);

    kvs_skip_get(skipList, "3");
    kvs_skip_get(skipList, "7");
    kvs_skip_mod(skipList, "3","thirty1");
    kvs_skip_get(skipList, "3");
    int res = kvs_skip_mod(skipList,"7", "seven"); 
    printf("%d\n", res);

    kvs_skip_del(skipList, "3");
    kvs_skip_get(skipList, "3");

    return 0;
}
#endif