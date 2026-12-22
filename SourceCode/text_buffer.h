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
    int keep_history;           /* 1 (the default): edits go on undoStack. The server
                                   sets 0 and keeps each user's history itself (undo.c). */
} TextBuffer;

TextBuffer* createBuffer();
LineNode* createLineNode(const char *text);
void insertLine(TextBuffer *buffer, int position, const char *text);
void deleteLine(TextBuffer *buffer, int position);
void updateLine(TextBuffer *buffer, int position, const char *newText);
void splitLine(TextBuffer *buffer, int position, int col);   /* text from col on becomes the next line */
void joinLines(TextBuffer *buffer, int position);            /* append the next line to this one */
void printBuffer(TextBuffer *buffer);
void freeBuffer(TextBuffer *buffer);
/* Undo/redo return the operation that was undone/redone (owned by the buffer,
 * valid until the next edit), or NULL if there was nothing to undo/redo. */
const EditOperation* undo(TextBuffer *buffer);
const EditOperation* redo(TextBuffer *buffer);
/* The operation the next undo/redo would apply, without applying it (NULL if none). */
const EditOperation* peekUndo(TextBuffer *buffer);
const EditOperation* peekRedo(TextBuffer *buffer);

/* Text of the line at position, or NULL if out of range. */
const char* getLine(TextBuffer *buffer, int position);
/* Append a line without recording undo history (used when loading a document). */
void appendLineNoHistory(TextBuffer *buffer, const char *text);


char* buffer_to_string(TextBuffer *buffer);
int valid_position(TextBuffer *buffer, int pos);
void clearBuffer(TextBuffer *buffer);
/* Forget all undo/redo history, keeping the text. */
void clearHistory(TextBuffer *buffer);
/* Replace the whole buffer with text (split on '\n') and reset undo/redo history. */
void loadText(TextBuffer *buffer, const char *text);

#endif
