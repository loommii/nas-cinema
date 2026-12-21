<script setup lang="ts">
import { withBase } from 'valaxy'

defineProps<{
  src: string
  alt?: string
}>()
</script>

<template>
  <img :src="withBase(src)" :alt="alt">
</template>
