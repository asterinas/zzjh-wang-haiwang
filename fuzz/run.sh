#!/bin/bash
taskset -c 7 crosvm run \
	--disable-sandbox \
	--cpus 1 --mem 512 \
	--block "path=./ubuntu.img,root=false" \
	--serial type=stdout,stdin=true,console=true,earlycon=true \
	--params "root=/dev/vda2 console=ttyS0,115200n8 earlyprintk=ttyS0,115200n8" \
	--protected-vm-without-firmware \
	./bzImage_pkvm_guest 
