# Tests
These tests are used to verify the functionality of the device.

## Integrity Tests
These are tests that verify the devices works as a flash drive, check speeds, read/writes are working etc.

``` bash
# f3 Can be used to write and then read back some data to verify
sudo mount /dev/sda1 /mnt/ # Mount the drive
f3write /mnt/
f3read /mnt/
```

This test was also done after removing the disk, inserting, unlocking, and running f3read to ensure data survives a cycle like this.

## Encryption Tests
These are tests to verify the cryptographic functions are working.
Build them with `KDF_ROUNDS` set to the same value as the firmware.

### SHA256 implementation

``` bash
cd test
make sha256_test # To test the sha256 function
./build/sha256_test
```

### PBKDF2-HMAC-SHA256 implementation

``` bash
cd test
make pbkdf2_test KDF_ROUNDS=600000
./build/pbkdf2_test
```

This compares the project KDF at 600,000 iterations against OpenSSL.

### AES-XTS Test

First write data through an unlocked Phantomdrive, then unmount it, remove the
SD card, and insert the SD card into the computer. Set the password and device
salt in `xts_test.c`. You can find the salt with:

``` bash
udevadm info --query=property --name=/dev/sdc | grep ID_SERIAL_SHORT
ID_SERIAL_SHORT=Phantomdrive_SN:3CFB1FA714546FF6
```

Then fill out the required values in `xts_test.c`:

``` C
const uint8_t password[] = "pineapple";
uint8_t salt[KDF_SALT_SIZE] = {0x3c, 0xfb, 0x1f, 0xa7, 0x14, 0x54, 0x6f, 0xf6};
```

Decrypt the raw SD card:

``` bash
cd test
make xts_test
sudo ./build/xts_test /dev/sdX
sudo losetup -Pf --show unencrypted.blob
sudo mount /dev/loop0p1 /mnt/
# Verify your files. You can use f3 if you like.
```

`xts_test` reads the ciphertext actually written by the device, derives the data
and tweak keys with the project KDF, and decrypts it with OpenSSL AES-256-XTS.
