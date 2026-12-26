#import "ObjCTry.h"

BOOL CloudeTryObjC(void (NS_NOESCAPE ^block)(void), NSError * _Nullable * _Nullable error) {
    @try {
        block();
        return YES;
    } @catch (NSException *exception) {
        if (error) {
            NSString *msg = [NSString stringWithFormat:@"%@: %@",
                             exception.name ?: @"NSException",
                             exception.reason ?: @"AVFoundation exception"];
            *error = [NSError errorWithDomain:@"com.cloudecam.objc"
                                         code:1
                                     userInfo:@{NSLocalizedDescriptionKey: msg}];
        }
        return NO;
    }
}
