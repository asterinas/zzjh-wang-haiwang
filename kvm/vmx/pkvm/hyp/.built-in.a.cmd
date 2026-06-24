savedcmd_arch/x86/kvm/vmx/pkvm/hyp/built-in.a := rm -f arch/x86/kvm/vmx/pkvm/hyp/built-in.a;  printf "arch/x86/kvm/vmx/pkvm/hyp/%s " pkvm.o | xargs ar cDPrST arch/x86/kvm/vmx/pkvm/hyp/built-in.a
