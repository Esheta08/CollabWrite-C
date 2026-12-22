#include "text_buffer.h"
#include "editoperation.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static char *xstrdup(const char *s) {
    char *d = strdup(s ? s : "");
    if (!d) {
        fprintf(stderr, "Memory allocation failed\n");
        exit(1);
    }
    return d;
}

TextBuffer* createBuffer() {
    TextBuffer *buffer = (TextBuffer*)malloc(sizeof(TextBuffer));
    if (!buffer) {
        fprintf(stderr, "Memory allocation failed for TextBuffer\n");
        exit(1);
    }
    buffer->head = buffer->tail = NULL;
    buffer->line_count = 0;
    buffer->undoStack = createStack();
    buffer->redoStack = createStack();
    buffer->keep_history = 1;
    return buffer;
}

LineNode* createLineNode(const char *text) {
    LineNode *newNode = (LineNode*)malloc(sizeof(LineNode));
    if (!newNode) {
        fprintf(stderr, "Memory allocation failed\n");
        exit(1);
    }
    newNode->line = xstrdup(text);
    newNode->prev = newNode->next = NULL;
    return newNode;
}

static LineNode *node_at(TextBuffer *buffer, int position) {
    LineNode *curr = buffer->head;
    for (int i = 0; i < position && curr; i++) curr = curr->next;
    return curr;
}

/* --- Raw edits: change the text only, never touch undo/redo history --- */

static void raw_insert(TextBuffer *buffer, int position, const char *text) {
    LineNode *newNode = createLineNode(text);
    if (buffer->line_count == 0) {
        buffer->head = buffer->tail = newNode;
    } else if (position == 0) {
        newNode->next = buffer->head;
        buffer->head->prev = newNode;
        buffer->head = newNode;
    } else if (position == buffer->line_count) {
        buffer->tail->next = newNode;
        newNode->prev = buffer->tail;
        buffer->tail = newNode;
    } else {
        LineNode *curr = node_at(buffer, position - 1);
        newNode->next = curr->next;
        newNode->prev = curr;
        curr->next->prev = newNode;
        curr->next = newNode;
    }
    buffer->line_count++;
}

/* Removes the line and returns its text (caller frees). */
static char *raw_delete(TextBuffer *buffer, int position) {
    LineNode *curr = node_at(buffer, position);
    if (curr->prev) curr->prev->next = curr->next;
    else buffer->head = curr->next;
    if (curr->next) curr->next->prev = curr->prev;
    else buffer->tail = curr->prev;
    char *text = curr->line;
    free(curr);
    buffer->line_count--;
    return text;
}

/* Replaces the line's text and returns the old text (caller frees). */
static char *raw_update(TextBuffer *buffer, int position, const char *newText) {
    LineNode *curr = node_at(buffer, position);
    char *old = curr->line;
    curr->line = xstrdup(newText);
    return old;
}

/* Record a new user edit: push it on the undo stack and drop the redo history.
 * Takes ownership of oldText/newText. */
static void record(TextBuffer *buffer, int type, int position, char *oldText, char *newText) {
    if (!buffer->keep_history) {
        free(oldText);
        free(newText);
        return;
    }
    EditOperation *op = (EditOperation*)malloc(sizeof(EditOperation));
    if (!op) {
        fprintf(stderr, "Memory allocation failed\n");
        exit(1);
    }
    op->type = type;
    op->position = position;
    op->oldText = oldText;
    op->newText = newText;
    op->next = NULL;
    pushOperation(buffer->undoStack, op);
    clearStack(buffer->redoStack);
}

/* --- Public edits: change the text and record history --- */

void insertLine(TextBuffer *buffer, int position, const char *text) {
    if (position < 0 || position > buffer->line_count) return;
    raw_insert(buffer, position, text);
    record(buffer, INSERT_OP, position, NULL, xstrdup(text));
}

void deleteLine(TextBuffer *buffer, int position) {
    if (position < 0 || position >= buffer->line_count) return;
    char *old = raw_delete(buffer, position);
    record(buffer, DELETE_OP, position, old, NULL);
}

void updateLine(TextBuffer *buffer, int position, const char *newText) {
    if (position < 0 || position >= buffer->line_count) return;
    char *old = raw_update(buffer, position, newText);
    record(buffer, UPDATE_OP, position, old, xstrdup(newText));
}

/* Line `position` keeps its first `col` characters; the rest become a new line after it. */
static void raw_split(TextBuffer *buffer, int position, int col) {
    LineNode *curr = node_at(buffer, position);
    raw_insert(buffer, position + 1, curr->line + col);
    curr->line[col] = '\0';
}

/* Append line position + 1 to line `position` and remove it. */
static void raw_join(TextBuffer *buffer, int position) {
    char *next = raw_delete(buffer, position + 1);
    LineNode *curr = node_at(buffer, position);
    size_t a = strlen(curr->line), b = strlen(next);
    char *joined = (char *)malloc(a + b + 1);
    if (!joined) {
        fprintf(stderr, "Memory allocation failed\n");
        exit(1);
    }
    memcpy(joined, curr->line, a);
    memcpy(joined + a, next, b + 1);
    free(curr->line);
    free(next);
    curr->line = joined;
}

void splitLine(TextBuffer *buffer, int position, int col) {
    if (position < 0 || position >= buffer->line_count) return;
    const char *line = node_at(buffer, position)->line;
    if (col < 0 || (size_t)col > strlen(line)) return;
    char *old = xstrdup(line);
    raw_split(buffer, position, col);
    record(buffer, SPLIT_OP, position, old, xstrdup(getLine(buffer, position)));
}

void joinLines(TextBuffer *buffer, int position) {
    if (position < 0 || position + 1 >= buffer->line_count) return;
    char *old = xstrdup(node_at(buffer, position)->line);
    raw_join(buffer, position);
    record(buffer, JOIN_OP, position, old, xstrdup(getLine(buffer, position)));
}

void printBuffer(TextBuffer *buffer) {
    LineNode *curr = buffer->head;
    int lineNum = 0;
    while (curr) {
        printf("%d: %s\n", lineNum, curr->line);
        curr = curr->next;
        lineNum++;
    }
}

void freeBuffer(TextBuffer *buffer) {
    if (!buffer) return;
    LineNode *curr = buffer->head;
    while (curr) {
        LineNode *temp = curr;
        curr = curr->next;
        free(temp->line);
        free(temp);
    }
    freeStack(buffer->undoStack);
    freeStack(buffer->redoStack);
    free(buffer);
}

/* Undo applies the inverse of the last edit WITHOUT recording it as a new edit,
 * so repeated UNDOs walk back through history and REDO stays available. */
const EditOperation* undo(TextBuffer *buffer) {
    if (isStackEmpty(buffer->undoStack)) return NULL;

    EditOperation *op = popOperation(buffer->undoStack);
    switch (op->type) {
        case INSERT_OP: free(raw_delete(buffer, op->position)); break;
        case DELETE_OP: raw_insert(buffer, op->position, op->oldText); break;
        case UPDATE_OP: free(raw_update(buffer, op->position, op->oldText)); break;
        case SPLIT_OP:  raw_join(buffer, op->position); break;
        case JOIN_OP:   raw_split(buffer, op->position, (int)strlen(op->oldText)); break;
    }
    pushOperation(buffer->redoStack, op);
    return op;
}

const EditOperation* redo(TextBuffer *buffer) {
    if (isStackEmpty(buffer->redoStack)) return NULL;

    EditOperation *op = popOperation(buffer->redoStack);
    switch (op->type) {
        case INSERT_OP: raw_insert(buffer, op->position, op->newText); break;
        case DELETE_OP: free(raw_delete(buffer, op->position)); break;
        case UPDATE_OP: free(raw_update(buffer, op->position, op->newText)); break;
        case SPLIT_OP:  raw_split(buffer, op->position, (int)strlen(op->newText)); break;
        case JOIN_OP:   raw_join(buffer, op->position); break;
    }
    pushOperation(buffer->undoStack, op);
    return op;
}

const EditOperation* peekUndo(TextBuffer *buffer) {
    return buffer->undoStack->top;
}

const EditOperation* peekRedo(TextBuffer *buffer) {
    return buffer->redoStack->top;
}

const char* getLine(TextBuffer *buffer, int position) {
    if (position < 0 || position >= buffer->line_count) return NULL;
    return node_at(buffer, position)->line;
}

void appendLineNoHistory(TextBuffer *buffer, const char *text) {
    raw_insert(buffer, buffer->line_count, text);
}

char* buffer_to_string(TextBuffer *buffer) {
    if (!buffer) return NULL;
    size_t total = 1;
    for (LineNode *curr = buffer->head; curr; curr = curr->next)
        total += strlen(curr->line) + 1; /* +1 for '\n' */

    char *result = (char*)malloc(total);
    if (!result) return NULL;

    char *out = result;
    for (LineNode *curr = buffer->head; curr; curr = curr->next) {
        size_t len = strlen(curr->line);
        memcpy(out, curr->line, len);
        out += len;
        *out++ = '\n';
    }
    *out = '\0';
    return result;
}

int valid_position(TextBuffer *buffer, int pos) {
    return buffer && pos >= 0 && pos <= buffer->line_count;
}

void clearBuffer(TextBuffer *buffer) {
    LineNode *curr = buffer->head;
    while (curr) {
        LineNode *tmp = curr;
        curr = curr->next;
        free(tmp->line);
        free(tmp);
    }
    buffer->head = buffer->tail = NULL;
    buffer->line_count = 0;
    clearStack(buffer->undoStack);
    clearStack(buffer->redoStack);
}

void clearHistory(TextBuffer *buffer) {
    clearStack(buffer->undoStack);
    clearStack(buffer->redoStack);
}

void loadText(TextBuffer *buffer, const char *text) {
    clearBuffer(buffer);
    if (!text) return;
    const char *start = text;
    while (*start) {
        const char *nl = strchr(start, '\n');
        size_t len = nl ? (size_t)(nl - start) : strlen(start);
        char *line = (char*)malloc(len + 1);
        if (!line) {
            fprintf(stderr, "Memory allocation failed\n");
            exit(1);
        }
        memcpy(line, start, len);
        line[len] = '\0';
        raw_insert(buffer, buffer->line_count, line);
        free(line);
        if (!nl) break;
        start = nl + 1;
    }
}
