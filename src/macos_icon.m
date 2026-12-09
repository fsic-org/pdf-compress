#import <Cocoa/Cocoa.h>

void pdf_macos_set_dock_icon(const char *png_path);

void pdf_macos_set_dock_icon(const char *png_path) {
    if (!png_path) return;
    @autoreleasepool {
        NSString *path = [NSString stringWithUTF8String:png_path];
        if (!path) return;
        NSImage *img = [[NSImage alloc] initWithContentsOfFile:path];
        if (img) {
            [NSApp setApplicationIconImage:img];
            [img release];
        }
    }
}
