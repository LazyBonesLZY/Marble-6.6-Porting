/* SPDX-License-Identifier: GPL-2.0-only */
/* Included only by WALT, after its native admission and topology helpers. */
#ifdef CONFIG_MARBLE_SA_CORE
static bool msa_group(struct task_struct *p, struct pid __rcu **slot)
{
	struct pid *id;
	bool match;

	rcu_read_lock();
	id = rcu_dereference(*slot);
	match = id && id == task_tgid(p);
	rcu_read_unlock();
	return match;
}

static bool msa_wake_idle(struct task_struct *p)
{
	struct walt_task_struct *wts = marble_sa_wts(p);
	u32 scene, ux, im, app_im;
	bool top, app_rt;

	if (!READ_ONCE(marble_sa.enabled) || !marble_sa_normal(p))
		return false;
	if (!marble_sa_current(wts))
		return marble_sa_timed_ux(wts) != 0;
	im = READ_ONCE(wts->sa_im);
	if (im & MSA_IM_COMPRESS_THREAD)
		return false;
	ux = marble_sa_system_ux(wts);
	app_im = READ_ONCE(wts->sa_app_im);
	if (!ux && !im && !READ_ONCE(wts->sa_app_ux) && !app_im)
		return false;
	scene = READ_ONCE(marble_sa.scene);
	top = task_in_related_thread_group(p) || msa_group(p, &marble_sa.top);
	app_rt = top && (app_im & MSA_IM_RENDER_THREAD);
	/* App hints are local to foreground/audio groups and never create MVP. */
	if (READ_ONCE(marble_sa.audio_enable) &&
	    task_util(p) <= READ_ONCE(marble_sa.audio_threshold) &&
	    ((im & MSA_IM_AUDIO) || ((app_im & MSA_IM_AUDIO) &&
	     (top || msa_group(p, &marble_sa.audio))))) {
		marble_sa_im_hit(MSA_IM_HIT_AUDIO);
		return true;
	}
	if (top && (READ_ONCE(wts->sa_app_ux) & MSA_TYPES)) {
		marble_sa_im_hit(MSA_IM_HIT_APP_UX);
		return true;
	}
	if (im & MSA_IM_SS_LOCK_OWNER) {
		marble_sa_im_hit(MSA_IM_HIT_SS_LOCK);
		return true;
	}
	if ((scene & MSA_CAMERA) && ((ux & MSA_LISTPICK) || (im & MSA_IM_CAMERA_HAL))) {
		/* Honor donor IM_FLAG_AUDIO_CAMERA_HAL suppression when audio is active. */
		if ((im & MSA_IM_AUDIO_CAMERA_HAL) && READ_ONCE(marble_sa.audio_status)) {
			marble_sa_im_hit(MSA_IM_HIT_CAM_SUPPRESSED);
			return false;
		}
		marble_sa_im_hit(MSA_IM_HIT_CAMERA);
		return true;
	}
	if ((scene & (MSA_ANIM | MSA_ANIM_START | MSA_SLIDE | MSA_LAUNCHER_SI | MSA_SCENE_EXT)) &&
	    ((im & (MSA_IM_SF | MSA_IM_RENDERENGINE | MSA_IM_LAUNCHER | MSA_IM_RENDER_THREAD)) ||
	     app_rt || (app_im & MSA_IM_RENDER_THREAD) || (top && (im & MSA_IM_HWBINDER)))) {
		marble_sa_im_hit((im & MSA_IM_HWBINDER) ? MSA_IM_HIT_HWBINDER : MSA_IM_HIT_ANIM);
		return true;
	}
	if (top && (scene & (MSA_LAUNCH | MSA_INPUT)) &&
	    ((ux & (MSA_HEAVY | MSA_ANIMATOR)) || app_rt ||
	     (im & (MSA_IM_WEBVIEW | MSA_IM_RENDER_THREAD | MSA_IM_SF | MSA_IM_RENDERENGINE)))) {
		marble_sa_im_hit(MSA_IM_HIT_INPUT);
		return true;
	}
	if ((scene & MSA_INPUT) && (im & (MSA_IM_WEBVIEW | MSA_IM_RENDER_THREAD))) {
		marble_sa_im_hit(MSA_IM_HIT_INPUT);
		return true;
	}
	if ((im & MSA_IM_SYSTEMSERVER) &&
	    (scene & (MSA_LAUNCH | MSA_ANIM_START | MSA_INPUT)) &&
	    (ux & (MSA_LIGHT | MSA_HEAVY | MSA_ANIMATOR))) {
		marble_sa_im_hit(MSA_IM_HIT_SYSTEMSERVER);
		return true;
	}
	return (ux & (MSA_LIGHT | MSA_ANIMATOR)) ||
	       ((ux & MSA_TYPES) && (ux >> 24) >= 5);
}

/* A preference, never an affinity change or an unconditional migration. */
static int msa_pipeline_idle_cpu(struct task_struct *p, struct find_best_target_env *env)
{
	struct walt_task_struct *wts = marble_sa_wts(p);
	int cpu;

	if (!READ_ONCE(marble_sa.enabled) || !marble_sa_current(wts) || !READ_ONCE(wts->sa_pipe))
		return -1;
	cpu = ((READ_ONCE(wts->sa_pipe) >> 8) & 0xff) - 1;
	if (cpu < 0 || cpu >= nr_cpu_ids || cpu >= WALT_NR_CPUS ||
	    !marble_sa_normal(p) || is_migration_disabled(p) ||
	    walt_pipeline_low_latency_task(p) || env->strict_max ||
	    !cpumask_test_cpu(cpu, p->cpus_ptr) || !cpu_online(cpu) ||
	    cpu_partial_halted(cpu) || !available_idle_cpu(cpu) ||
	    capacity_orig_of(cpu) < capacity_orig_of(env->start_cpu) ||
	    !task_fits_max(p, cpu) || __cpu_overutilized(cpu, uclamp_task_util(p)) ||
	    walt_should_reject_fbt_cpu(&per_cpu(walt_rq, cpu), p, cpu,
				       env->order_index, env))
		return -1;
	return cpu;
}
#endif
