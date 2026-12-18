# Commands sent to the xv6 shell for the ext2 smoke test.

mkdir /mnt
mount ext2 /mnt
ls /mnt
cat /mnt/hello.c
cat /mnt/verylongfilename.txt
echo ext2-long-ok > /mnt/ext2_long_filename_test.txt
cat /mnt/ext2_long_filename_test.txt
rm /mnt/ext2_long_filename_test.txt
echo ext2-maxpath160-ok > /mnt/ext2_path_beyond_legacy_128_limit_0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef_tail.txt
ls /mnt
cat /mnt/ext2_path_beyond_legacy_128_limit_0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef_tail.txt
rm /mnt/ext2_path_beyond_legacy_128_limit_0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef_tail.txt
echo ext2-first > /mnt/a.txt
cat /mnt/a.txt
echo ext2-second > /mnt/a.txt
cat /mnt/a.txt
rm /mnt/a.txt
mkdir /mnt/d1
mkdir /mnt/d1/d2
echo ext2-nested > /mnt/d1/d2/f.txt
cat /mnt/d1/d2/f.txt
bigfile /mnt/bigfile
wc /mnt/hostbig.bin
echo EXT2_DONE
