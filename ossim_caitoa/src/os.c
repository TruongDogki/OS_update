
#include "cpu.h"
#include "timer.h"
#include "sched.h"
#include "loader.h"
#include "mm.h"
#ifdef MM64
#include "mm64.h"
#endif

#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

static int time_slot;
static int num_cpus;
static volatile int done = 0;
static struct krnl_t os;

#ifdef MM_PAGING
static unsigned long memramsz;
static unsigned long memswpsz[PAGING_MAX_MMSWP];

struct mmpaging_ld_args {
	/* A dispatched argument struct to compact many-fields passing to loader */
	int vmemsz;
	struct memphy_struct *mram;
	struct memphy_struct **mswp;
	struct memphy_struct *active_mswp;
	int active_mswp_id;
	struct timer_id_t  *timer_id;
};
#endif

static struct ld_args{
	char ** path;
	unsigned long * start_time;
#ifdef MLQ_SCHED
	unsigned long * prio;
#endif
} ld_processes;
int num_processes;

struct cpu_args {
	struct timer_id_t * timer_id;
	int id;
};


static void * cpu_routine(void * args) {
    struct timer_id_t * timer_id = ((struct cpu_args*)args)->timer_id;
    int id = ((struct cpu_args*)args)->id;
    int time_left = 0;
    struct pcb_t * proc = NULL;
    int just_finished = 0;

    while (1) {
        if (proc == NULL) {
            proc = get_proc();
        } else if (proc->pc == proc->code->size) {
            printf("\tCPU %d: Processed %2d has finished\n", id, proc->pid);
            free(proc);
            proc = get_proc();
            time_left = 0;
            just_finished = 1;
        } else if (time_left == 0) {
            printf("\tCPU %d: Put process %2d to run queue\n", id, proc->pid);
            put_proc(proc);
            proc = get_proc();
        }

        if (proc == NULL) {
            if (done) {
                proc = get_proc();   /* final drain */
                if (proc == NULL) {
                    printf("\tCPU %d stopped\n", id);
                    break;
                }
            } else {
                if (!just_finished) {
                    next_slot(timer_id);
                }
                just_finished = 0;
                continue;
            }
        }

        just_finished = 0;

        if (time_left == 0) {
            printf("\tCPU %d: Dispatched process %2d\n", id, proc->pid);
            time_left = time_slot;
        }

        run(proc);
        time_left--;
        next_slot(timer_id);
    }

    detach_event(timer_id);
    pthread_exit(NULL);
    return NULL;
}

static void * ld_routine(void * args) {
#ifdef MM_PAGING
	struct memphy_struct* mram = ((struct mmpaging_ld_args *)args)->mram;
	struct memphy_struct** mswp = ((struct mmpaging_ld_args *)args)->mswp;
	struct memphy_struct* active_mswp = ((struct mmpaging_ld_args *)args)->active_mswp;
	struct timer_id_t * timer_id = ((struct mmpaging_ld_args *)args)->timer_id;
#else
	struct timer_id_t * timer_id = (struct timer_id_t*)args;
#endif
	int i = 0;
  /* TODO init kernel page table directory */
#ifdef MM64
	os.krnl_pgd = malloc(PAGING64_MAX_PGN * sizeof(addr_t));
	os.krnl_p4d = malloc(PAGING64_MAX_PGN * sizeof(addr_t));
	os.krnl_pud = malloc(PAGING64_MAX_PGN * sizeof(addr_t));
	os.krnl_pmd = malloc(PAGING64_MAX_PGN * sizeof(addr_t));
	os.krnl_pt = malloc(PAGING64_MAX_PGN * sizeof(addr_t));

	for (i = 0; i < PAGING64_MAX_PGN; i++)
	{
	   os.krnl_pgd[i] = (addr_t)os.krnl_p4d;
	   os.krnl_p4d[i] = (addr_t)os.krnl_pud;
	   os.krnl_pud[i] = (addr_t)os.krnl_pmd;
	   os.krnl_pmd[i] = (addr_t)os.krnl_pt;
	   os.krnl_pt[i] = 0;
	}
#else
	os.krnl_pgd = malloc(PAGING_MAX_PGN * sizeof(uint32_t));
#endif
	i=0;
	printf("ld_routine\n");
while (i < num_processes) {
    struct pcb_t * proc = load(ld_processes.path[i]);
    if (proc == NULL) {
        printf("FATAL ERROR: Could not load process file at: '%s'\n", ld_processes.path[i]);
        exit(1); 
    }
    struct krnl_t * krnl = proc->krnl = &os;	

#ifdef MLQ_SCHED
    proc->prio = ld_processes.prio[i];   // ← use config priority
#endif
    while (current_time() < ld_processes.start_time[i]) {
        next_slot(timer_id);
    }
#ifdef MM_PAGING
    krnl->mm = malloc(sizeof(struct mm_struct));
    init_mm(krnl->mm, proc);
    krnl->mram = mram;
    krnl->mswp = mswp;
    krnl->active_mswp = active_mswp;
#endif

    // ← printf BEFORE free and increment
    printf("\tLoaded a process at %s, PID: %d PRIO: %d\n",
        ld_processes.path[i], proc->pid, proc->prio);
    add_proc(proc);
    proc = NULL;
    free(ld_processes.path[i]);
    i++;

    if (i == num_processes) {
        done = 1;
    }
    next_slot(timer_id);
}
free(ld_processes.path);
free(ld_processes.start_time);
#ifdef MLQ_SCHED
free(ld_processes.prio);
#endif
detach_event(timer_id);
pthread_exit(NULL);
}

static void read_config(const char * path) {
    FILE * file;
    if ((file = fopen(path, "r")) == NULL) {
        printf("Cannot find configure file at %s\n", path);
        exit(1);
    }

    char header[100];
    fgets(header, sizeof(header), file);
    sscanf(header, "%d %d %d", &time_slot, &num_cpus, &num_processes);

    ld_processes.path = (char**)malloc(sizeof(char*) * num_processes);
    ld_processes.start_time = (unsigned long*)
        malloc(sizeof(unsigned long) * num_processes);

#ifdef MM_PAGING
    int sit;
#ifdef MM_FIXED_MEMSZ
    memramsz  =  0x100000;
    memswpsz[0] = 0x100000;
    for(sit = 1; sit < PAGING_MAX_MMSWP; sit++)
        memswpsz[sit] = 0;
#else
    fscanf(file, FORMAT_ARG "\n", &memramsz);
    for(sit = 0; sit < PAGING_MAX_MMSWP; sit++)
        fscanf(file, FORMAT_ARG, &(memswpsz[sit]));
    fscanf(file, "\n");
#endif
#endif

#ifdef MLQ_SCHED
    ld_processes.prio = (unsigned long*)
        malloc(sizeof(unsigned long) * num_processes);
#endif

    int i;
    for (i = 0; i < num_processes; i++) {
        ld_processes.path[i] = (char*)malloc(sizeof(char) * 100);
        ld_processes.path[i][0] = '\0';
        strcat(ld_processes.path[i], "input/proc/");
        char proc[100];
        proc[0] = '\0';
#ifdef MLQ_SCHED
        fscanf(file, "%lu %s %lu",
            &ld_processes.start_time[i],
            proc,
            &ld_processes.prio[i]);
#else
        unsigned long dummy_prio;
        fscanf(file, "%lu %s %lu",
            &ld_processes.start_time[i],
            proc,
            &dummy_prio);
#endif
        strcat(ld_processes.path[i], proc);
    }
    fclose(file);
}

int main(int argc, char * argv[]) {
	/* Read config */
	if (argc != 2) {
		printf("Usage: os [path to configure file]\n");
		return 1;
	}
	char path[100];
	path[0] = '\0';
	strcat(path, "input/");
	strcat(path, argv[1]);
	read_config(path);

	pthread_t * cpu = (pthread_t*)malloc(num_cpus * sizeof(pthread_t));
	struct cpu_args * args =
		(struct cpu_args*)malloc(sizeof(struct cpu_args) * num_cpus);
	pthread_t ld;
	
	/* Init timer */
	int i;
	for (i = 0; i < num_cpus; i++) {
		args[i].timer_id = attach_event();
		args[i].id = i;
	}
	struct timer_id_t * ld_event = attach_event();
	start_timer();

#ifdef MM_PAGING
	/* Init all MEMPHY include 1 MEMRAM and n of MEMSWP */
	int rdmflag = 1; /* By default memphy is RANDOM ACCESS MEMORY */

	struct memphy_struct mram;
	struct memphy_struct mswp[PAGING_MAX_MMSWP];

	/* Create MEM RAM */
	init_memphy(&mram, memramsz, rdmflag);

        /* Create all MEM SWAP */ 
	int sit;
	for(sit = 0; sit < PAGING_MAX_MMSWP; sit++)
	       init_memphy(&mswp[sit], memswpsz[sit], rdmflag);

	/* In Paging mode, it needs passing the system mem to each PCB through loader*/
	struct mmpaging_ld_args *mm_ld_args = malloc(sizeof(struct mmpaging_ld_args));

	mm_ld_args->timer_id = ld_event;
	mm_ld_args->mram = (struct memphy_struct *) &mram;
	mm_ld_args->mswp = (struct memphy_struct**) &mswp;
	mm_ld_args->active_mswp = (struct memphy_struct *) &mswp[0];
        mm_ld_args->active_mswp_id = 0;


#endif

	/* Init scheduler */
	init_scheduler();

	/* Run CPU and loader */
#ifdef MM_PAGING
	pthread_create(&ld, NULL, ld_routine, (void*)mm_ld_args);
#else
	pthread_create(&ld, NULL, ld_routine, (void*)ld_event);
#endif
	for (i = 0; i < num_cpus; i++) {
		pthread_create(&cpu[i], NULL,
			cpu_routine, (void*)&args[i]);
	}

	/* Wait for CPU and loader finishing */
	for (i = 0; i < num_cpus; i++) {
		pthread_join(cpu[i], NULL);
	}
	pthread_join(ld, NULL);

	/* Stop timer */
	stop_timer();

	return 0;

}



