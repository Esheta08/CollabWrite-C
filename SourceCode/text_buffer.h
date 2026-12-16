#ifndef TEXT_BUFFER_H
#define TEXT_BUFFER_H

#include "editoperation.h"


typedef struct LineNode {
    char *line;
    struct LineNode *prev;
    struct LineNode *next;
} LineNode;

typedef struct TextBuffer {
    LineNode *head;
    LineNode *tail;
    int line_count;
    OperationStack *undoStack;  
    OperationStack *redoStack;  
} TextBuffer;

TextBuffer* createBuffer();
LineNode* createLineNode(const char *text);
void insertLine(TextBuffer *buffer, int position, const char *text);
void deleteLine(TextBuffer *buffer, int position);
void updateLine(TextBuffer *buffer, int position, const char *newText);
void printBuffer(TextBuffer *buffer);
void freeBuffer(TextBuffer *buffer);
/* Undo/redo return the operation that was undone/redone (owned by the buffer,
 * valid until the next edit), or NULL if there was nothing to undo/redo. */
const EditOperation* undo(TextBuffer *buffer);
const EditOperation* redo(TextBuffer *buffer);


char* buffer_to_string(TextBuffer *buffer);
int valid_position(TextBuffer *buffer, int pos);
void clearBuffer(TextBuffer *buffer);
/* Replace the whole buffer with text (split on '\n') and reset undo/redo history. */
void loadText(TextBuffer *buffer, const char *text);

#endif
