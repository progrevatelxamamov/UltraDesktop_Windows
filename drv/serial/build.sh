#!/bin/sh

gcc -ffreestanding -mcmodel=large -fno-pic -fno-pie -O2 -c serial.c -o serial.ko
