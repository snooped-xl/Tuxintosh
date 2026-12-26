// SPDX-License-Identifier: GPL-3.0-or-later
// Spotlight owns its UI. Accept only a user-initiated drag or an explicit
// paste command. Never observe typing, menu titles or pasteboard changes.
static BOOL valid(NSString *);
static BOOL ask(NSString *,NSString *,NSString *);
static void revealLinux(NSArray<NSString *> *paths) {
    NSMutableArray *urls=[NSMutableArray array];
    for(NSString *path in paths)if(valid(path))[urls addObject:[NSURL fileURLWithPath:path]];
    if(urls.count && indexingEnabled()){
        [NSApp activateIgnoringOtherApps:YES];
        [NSWorkspace.sharedWorkspace activateFileViewerSelectingURLs:urls];
    }
}
@interface LinuxSelection : NSVisualEffectView <NSDraggingDestination>
@property BOOL busy;
@end
@implementation LinuxSelection
- (NSDragOperation)draggingEntered:(id<NSDraggingInfo>)sender {
    return !self.busy && indexingEnabled() && [sender.draggingPasteboard availableTypeFromArray:@[NSPasteboardTypeString]] ? NSDragOperationCopy:NSDragOperationNone;
}
- (BOOL)performDragOperation:(id<NSDraggingInfo>)sender {
    return [self findText:[sender.draggingPasteboard stringForType:NSPasteboardTypeString]];
}
- (void)chooseFolder:(NSMenuItem *)sender {
    revealLinux(sender.representedObject);
}
- (void)showLocations:(NSArray *)paths {
    // Select existing files in Finder. Do not make aliases, duplicate user
    // files or open one window per match when results span many folders.
    if(!indexingEnabled())return;
    if(![paths isKindOfClass:NSArray.class] || paths.count>32){
        ask(@"Spotlight is unavailable",@"Wait a moment, then try again.",nil);return;
    }
    NSMutableDictionary *groups=[NSMutableDictionary dictionary];
    NSMutableArray *order=[NSMutableArray array];
    for(NSString *p in paths){
        if(!valid(p))continue;
        NSString *dir=p.stringByDeletingLastPathComponent;
        if(!groups[dir]){groups[dir]=[NSMutableArray array];[order addObject:dir];}
        [groups[dir] addObject:p];
    }
    if(!order.count){
        ask(@"No Linux matches",@"Try a shorter name, or allow time for new files to be indexed.",nil);return;
    }
    if(order.count==1){revealLinux(groups[order.firstObject]);return;}
    NSMenu *menu=[NSMenu new];
    [[menu addItemWithTitle:@"Show matches in Finder" action:NULL keyEquivalent:@""]setEnabled:NO];
    for(NSString *dir in order){
        NSString *title=[NSString stringWithFormat:@"%@  (%lu)",dir,(unsigned long)[groups[dir] count]];
        NSMenuItem *item=[menu addItemWithTitle:title action:@selector(chooseFolder:) keyEquivalent:@""];
        item.target=self;item.representedObject=groups[dir];
    }
    [menu popUpMenuPositioningItem:nil atLocation:NSEvent.mouseLocation inView:nil];
}
- (BOOL)findText:(NSString *)text {
    if(self.busy || !indexingEnabled())return NO;
    text=[text stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet];
    if(!text.length || text.length>256 || [text rangeOfCharacterFromSet:NSCharacterSet.controlCharacterSet].location!=NSNotFound)return NO;
    NSData *data=[text dataUsingEncoding:NSUTF8StringEncoding];if(!data.length||data.length>1024)return NO;
    self.busy=YES;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED,0),^{ @autoreleasepool{
        NSArray *results=nil;
        @try {
            NSTask *job=[NSTask new];
            job.executableURL=[NSURL fileURLWithPath:@"/Library/Application Support/Apfelkern/TuxIndex.app/Contents/MacOS/TuxIndex"];
            job.arguments=@[@"--selection"];
            NSPipe *input=[NSPipe pipe],*output=[NSPipe pipe];
            job.standardInput=input;job.standardOutput=output;job.standardError=NSFileHandle.fileHandleWithNullDevice;
            // One short, bounded UTF-8 request. Only anonymous pipes cross
            // the process boundary. The term never appears in argv or logs.
            [input.fileHandleForWriting writeData:data];
            [input.fileHandleForWriting closeFile];
            if([job launchAndReturnError:nil]){
                NSData *raw=[output.fileHandleForReading readDataToEndOfFile];[job waitUntilExit];
                if(job.terminationStatus==0 && raw.length && raw.length<=256*1024)
                    results=[NSJSONSerialization JSONObjectWithData:raw options:0 error:nil];
            }
        } @catch(NSException *e){(void)e;}
        dispatch_async(dispatch_get_main_queue(),^{self.busy=NO;[self showLocations:results];});
    }});
    return YES;
}
- (void)pasteAndFind:(id)sender {
    (void)sender;
    if(!indexingEnabled() || ![self findText:[NSPasteboard.generalPasteboard stringForType:NSPasteboardTypeString]])NSBeep();
}
- (void)showOptions:(id)sender {
    (void)sender;
    NSMenu *menu=[NSMenu new];menu.autoenablesItems=NO;
    NSMenuItem *paste=[menu addItemWithTitle:@"Find Copied Text in Linux" action:@selector(pasteAndFind:) keyEquivalent:@""];
    paste.target=self;paste.enabled=indexingEnabled()&&!self.busy;
    [menu popUpMenuPositioningItem:nil atLocation:NSMakePoint(8,-2) inView:self];
}
- (void)rightMouseDown:(NSEvent *)event {[self showOptions:event];}
- (void)mouseDown:(NSEvent *)event {[self showOptions:event];}
@end
