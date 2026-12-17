FROM redroid/redroid:14.0.0_64only-latest

COPY ubinderd /system/bin/ubinderd
COPY ubinder-netd /system/bin/ubinder-netd
COPY libubinder.so /system/lib64/libubinder.so
COPY libubinder.so /vendor/lib64/libubinder.so
COPY ubinder-entrypoint /system/bin/ubinder-entrypoint
COPY fix_etc /tmp/fix_etc
RUN ["/tmp/fix_etc"]
COPY libubinder.so /apex/com.android.runtime/lib64/bionic/libubinder.so
ADD rc-overlay.tar.gz /

ENTRYPOINT ["/system/bin/ubinder-entrypoint"]
