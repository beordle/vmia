#ifndef VMIA_COCOA_FILE_COPY_H
#define VMIA_COCOA_FILE_COPY_H

typedef int (*VmiaCopyCancelled)(void *context);

/* The source is a readable file or directory. Publish the copy only on success. */
int vmia_copy_drop_item(int source, int parent, const char *name);
int vmia_copy_drop_item_cancellable(int source, int parent, const char *name,
                                    VmiaCopyCancelled cancelled, void *context);
void vmia_remove_drop_item(int parent, const char *name);

#endif
